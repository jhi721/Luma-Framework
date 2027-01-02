#include "Effects/SuperResolution/D3D12/D3D12SuperResolution.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <mutex>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Effects/SuperResolution/D3D12/D3D12LumaTaa.hpp"
#include "Effects/SuperResolution/D3D12/D3D12Providers.hpp"
#include "Effects/SuperResolution/D3D12/D3D12SRBridge.hpp"
#include "Effects/SuperResolution/D3DRequest.hpp"
#include "Effects/SuperResolution/SRBridgeProviders.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourcePool.hpp"
#include "Settings/SettingsRegistry.hpp"
#if DEVELOPMENT
#include "Trace/D3D12/D3D12Capture.hpp"
#include "Trace/DebugDraw.hpp"
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace SR {
namespace {

using LumaTaaProvider = Providers::Provider<Type::LumaTaa, D3D12::LumaTaa::State, &D3D12::LumaTaa::Init>;
using Bridge::IS_BRIDGED;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
template <Type Kind>
using BridgeProvider = Providers::Provider<Kind, D3D12::SRBridge::State, &D3D12::SRBridge::Init<Kind>>;
using Backends = Providers::Set<BridgeProvider<Type::Dlss>, BridgeProvider<Type::Fsr3>, BridgeProvider<Type::Fsr4>, BridgeProvider<Type::XeSS>, LumaTaaProvider>;
#else
using Backends = D3D12::Native::Backends<LumaTaaProvider>;
#endif

struct DeviceState
{
   std::mutex mutex;
   bool initialized = false;
   bool released = false;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   std::shared_ptr<D3D12::SRBridge::Session> session;
   // `initialized` is for the providers of the helper, which can restart
   bool native_initialized = false;
   uint32_t helper_unused_frames = 0;
#endif
   Backends backends;
   Record record;
   std::optional<DrawOverrides> last_overrides; // Of the last draw the game asked for
   Fallback<D3D::Request> fallback{"D3D12"};
};

// `has_stream`: of a draw's list. The helper isn't started for a game that has none.
void EnsureInitialized(DeviceState& state, ID3D12Device* device, [[maybe_unused]] bool has_stream = false)
{
   if (state.released || !device)
      return;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   Bridge::EnsureInitialized(state, device, [&] { return has_stream ? D3D12::SRBridge::CreateSession(device) : nullptr; });
#else
   if (state.initialized)
      return;
   state.initialized = true;
   Providers::ForEach(state.backends, [&](auto& provider) {
      Providers::Init(provider, device);
      state.record.capabilities[size_t(provider.type)] = provider.state.capabilities;
   });
   ChooseActiveProvider(state.record);
#endif
}

constexpr uint64_t UAV_OUTPUT = "sr_output_uav"_h;

ID3D12Resource* EnsureUavOutput(ID3D12Device* device, ID3D12GraphicsCommandList* command_list, ID3D12Resource* output_resource,
   bool& needs_copy_back)
{
   needs_copy_back = false;
   const D3D12_RESOURCE_DESC desc = output_resource->GetDesc();
   if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0)
      return output_resource;
   needs_copy_back = true;
   // The output's UAV stand-in, copied back after the draw. In UNORDERED_ACCESS between draws.
   const Resources::Allocator::TextureDesc uav_desc = {.name = "SR output UAV",
      .width = uint32_t(desc.Width),
      .height = desc.Height,
      .format = desc.Format,
      .usage = Resources::Allocator::Usage::ShaderRead | Resources::Allocator::Usage::UnorderedAccess,
      .invalidation = Resources::Database::Invalidation::Idle};
   if (!Resources::Allocator::D3D12::Acquire(device, UAV_OUTPUT, uav_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
      return nullptr;
   return Resources::Allocator::D3D12::Reference(command_list, device, UAV_OUTPUT);
}

void TransitionIfNeeded(std::vector<D3D12_RESOURCE_BARRIER>& barriers, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   if (!resource || before == after)
      return;
   for (const D3D12_RESOURCE_BARRIER& existing : barriers)
   {
      if (existing.Transition.pResource == resource)
         return;
   }
   D3D12_RESOURCE_BARRIER barrier = {};
   barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
   barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
   barriers.push_back(barrier);
}

constexpr auto& BINDINGS = INPUT_BINDINGS<ID3D12Resource>;
constexpr auto INPUT_KEYS = [] {
   std::array<uint64_t, BINDINGS.size()> keys;
   for (size_t i = 0; i < keys.size(); ++i)
      keys[i] = BINDINGS[i].key;
   return keys;
}();
using Snapshots = std::array<Resources::Database::D3D12::EntryResource, BINDINGS.size()>;

bool HasStream([[maybe_unused]] ID3D12GraphicsCommandList* command_list)
{
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   return Hooks::Lifetime::GetState<D3D12::SRBridge::CommandStream>(command_list) != nullptr;
#else
   return false;
#endif
}

D3D::Request GetRequest(ID3D12Device* device, ID3D12GraphicsCommandList* command_list, const Snapshots& snapshots, const DrawOverrides& overrides)
{
   const DeviceData* const data = Devices::Find(device);
   D3D::Request request = {
      .settings = BuildSettingsData(GetOptions(), data ? data->GetResolutions() : Devices::DefaultResolutions(), overrides), .context_type = uint32_t(command_list->GetType()), .has_stream = HasStream(command_list)};
   for (size_t i = 0; i < request.inputs.size(); i++)
   {
      if (!snapshots[i].resource)
         continue;
      const D3D12_RESOURCE_DESC desc = snapshots[i].resource->GetDesc();
      request.inputs[i] = {.format = desc.Format,
         .size = {uint32_t(desc.Width), desc.Height},
         .mips_and_layers = {desc.MipLevels, desc.DepthOrArraySize},
         .samples = desc.SampleDesc.Count,
         .flags = uint32_t(desc.Flags)};
   }
   return request;
}

// With the provider that `record` has
Attempt Run(DeviceState& state, Record& record, Purpose purpose, ID3D12Device* device, ID3D12GraphicsCommandList* command_list, const Snapshots& snapshots, const DrawOverrides& overrides)
{
   DrawInputs<ID3D12Resource> inputs;
   D3D12_RESOURCE_STATES output_state = D3D12_RESOURCE_STATE_COMMON;
   for (size_t i = 0; i < BINDINGS.size(); ++i)
   {
      if (!IsRead(record.active_provider, BINDINGS[i].key))
         continue;
      inputs.*BINDINGS[i].field = snapshots[i].resource.Get();
      if (BINDINGS[i].usage == InputUsage::Output)
         output_state = snapshots[i].state;
   }
   const std::optional<Prepared> prepared = PrepareDraw(record, record.active_provider, device, overrides);
   if (!prepared)
      return {.refusal = Refusal{"the draw is too small"}, .is_provider = false};

   ID3D12Resource* const final_output = inputs.output_color;
   bool needs_copy_back = false;
   inputs.output_color = EnsureUavOutput(device, command_list, final_output, needs_copy_back);
   if (!inputs.output_color)
      return {.refusal = D3D::GetRefusal(device, Refusal{"the output's stand-in couldn't be made", true}), .is_provider = false};

   // Transition from the database's tagged/managed states and restore them after SR.
   const bool is_bridged = Bridge::IsBridged(state.backends, record.active_provider);
   std::vector<D3D12_RESOURCE_BARRIER> pre_barriers;
   pre_barriers.reserve(BINDINGS.size());
   for (size_t i = 0; i < BINDINGS.size(); ++i)
   {
      const auto& entry = snapshots[i];
      // The bridge adds its own barriers from that state
      if (IsRead(record.active_provider, BINDINGS[i].key) && BINDINGS[i].usage != InputUsage::Output && (is_bridged || !(entry.state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)))
         TransitionIfNeeded(pre_barriers, entry.resource.Get(), entry.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
   }
   if (!needs_copy_back)
      TransitionIfNeeded(pre_barriers, final_output, output_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

   Hooks::Scope::Guard scope;
   if (!pre_barriers.empty())
      command_list->ResourceBarrier(UINT(pre_barriers.size()), pre_barriers.data());

   Attempt attempt;
   attempt.drew = Providers::Visit(state.backends, record.active_provider, [&]<typename ProviderT>(ProviderT& provider) {
      provider.state.refusal.reset();
      bool drew = UpdateSettings(provider.state, command_list, prepared->settings);
      if (drew)
      {
         drew = Evaluate(provider.state, command_list, inputs, prepared->params);
         record.last_jitter_phases = GetJitterPhases(provider.state); // Those of the helper come with its reply
      }
      attempt.refusal = D3D::GetRefusal(device, std::move(provider.state.refusal));
      if constexpr (!IS_BRIDGED<ProviderT>)
      {
         if (purpose != Purpose::Draw && attempt.refusal)
         {
            ReleaseResources(provider.state); // Providers::ReleaseUnselected already ran for it
         }
      }
      return drew;
   });
   if (is_bridged && needs_copy_back)
   {
      Hooks::Lifetime::D3D12::Retain(command_list, final_output); // The list may be another recording since
   }

   if (attempt.drew && needs_copy_back)
   {
      std::vector<D3D12_RESOURCE_BARRIER> copy_pre;
      copy_pre.reserve(2);
      TransitionIfNeeded(copy_pre, inputs.output_color, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      TransitionIfNeeded(copy_pre, final_output, output_state, D3D12_RESOURCE_STATE_COPY_DEST);
      command_list->ResourceBarrier(UINT(copy_pre.size()), copy_pre.data());
      command_list->CopyResource(final_output, inputs.output_color);
      for (auto& b : copy_pre)
         std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
      command_list->ResourceBarrier(UINT(copy_pre.size()), copy_pre.data());
   }

   for (auto& b : pre_barriers)
      std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
   if (!pre_barriers.empty())
      command_list->ResourceBarrier(UINT(pre_barriers.size()), pre_barriers.data());

   Resources::Database::D3D12::RestoreListState(command_list);
   if (purpose != Purpose::Draw && !attempt.drew)
      return attempt;
   FinishDraw(record, device, *prepared, attempt.drew);
#if DEVELOPMENT
   if (Trace::DebugDraw::IsActive())
   {
      Trace::DebugDraw::CaptureSrPassD3D12(command_list, std::format("Super Resolution ({})", GetTypeName(record.active_provider)), inputs.source_color,
         inputs.depth_buffer, inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha, final_output);
   }
   if (Trace::Capture::IsCapturing())
   {
      Trace::Capture::D3D12::AddSrPass(command_list, DescribeDraw(record, *prepared, attempt.drew, needs_copy_back), inputs.source_color, inputs.depth_buffer,
         inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha, final_output);
   }
#endif
   return attempt;
}
} // namespace

void CreateDeviceObjects(ID3D12Device* device)
{
   if (!IsNeeded() || !device)
      return;
   Hooks::Lifetime::SetState<DeviceState>(device);
}

void ReleaseDeviceObjects(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   state->released = true;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   state->session.reset();
#endif
   Providers::ForEach(state->backends, [](auto& provider) { Deinit(provider.state); });
}

void UpdateAtPresent(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return;
   EnsureInitialized(*state, device);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   Bridge::RefreshCapabilities(*state); // The user may have chosen another provider than the one the helper prepared
#endif
   const DeviceData* const data = Devices::Find(device);
   state->fallback.Update(state->record, data ? data->GetResolutions().output : Math::uint2{}, GetSelection(), std::chrono::steady_clock::now());
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   Bridge::SetStatus(*state, state->session ? D3D12::SRBridge::GetStatus(*state->session) : "Luma-Upscaler.exe only draws in the command lists that Luma owns");
#endif
   UpdateAtPresent(state->record, device);
   if (state->last_overrides && state->record.active_provider == Type::LumaTaa)
   {
      if (const std::optional<Prepared> prepared = PrepareDraw(state->record, Type::LumaTaa, device, *state->last_overrides))
         D3D12::LumaTaa::PreparePipeline(std::get<LumaTaaProvider>(state->backends.providers).state, prepared->settings);
   }
   // A command list keeps what it still uses of the released provider
   if (CanReleaseUnselected(state->record))
   {
      Providers::ReleaseUnselected(state->backends, state->record.active_provider, Resources::Pool::GetOptions().idle_evict_frames, []<typename ProviderT>(ProviderT& provider) {
         // Those of the 64 bit helper share its process
         if constexpr (!IS_BRIDGED<ProviderT>)
            ReleaseResources(provider.state);
      });
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
      if (Bridge::UpdateUnused(*state, Resources::Pool::GetOptions().idle_evict_frames))
         D3D12::SRBridge::ReleaseTextures(*state->session);
#endif
   }
#if !defined(LUMA_USE_SR_BRIDGE) || !LUMA_USE_SR_BRIDGE
   D3D12::Native::ReleaseRetired(state->backends);
#endif
}

bool Draw(ID3D12GraphicsCommandList* command_list, const DrawOverrides& overrides)
{
   if (!IsNeeded() || !Settings::IsEnabled() || !command_list)
      return false;
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))) || !device)
      return false;
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device.Get());
   if (!state)
      return false;

   std::scoped_lock lock(state->mutex);
   if (state->released)
      return false;
   EnsureInitialized(*state, device.Get(), HasStream(command_list));
   if (std::ranges::none_of(state->record.capabilities, &Capabilities::supported))
      return false;
   Snapshots snapshots;
   Resources::Database::D3D12::ReferenceResources(command_list, device.Get(), INPUT_KEYS, snapshots);
   for (size_t i = 0; i < BINDINGS.size(); ++i)
   {
      if (BINDINGS[i].usage != InputUsage::Optional && !snapshots[i].resource)
         return false;
   }
   state->last_overrides = overrides;
   const D3D::Request request = GetRequest(device.Get(), command_list, snapshots, overrides);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   Bridge::UpdatePreparation(*state, device.Get(), request, overrides, [&](Type type, const Prepared& draw) {
      DrawInputs<ID3D12Resource> inputs;
      for (size_t i = 0; i < BINDINGS.size(); ++i)
         inputs.*BINDINGS[i].field = snapshots[i].resource.Get();
      return D3D12::SRBridge::Prepare(*state->session, command_list, type, draw.settings, draw.params, inputs);
   });
#endif
   return state->fallback.Draw(
      state->record, request, std::chrono::steady_clock::now(), [](Type) { return false; },
      [&](Record& record, Purpose purpose) { return Run(*state, record, purpose, device.Get(), command_list, snapshots, overrides); });
}

Type GetActiveType(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return Type::None;
   std::scoped_lock lock(state->mutex);
   return state->record.active_provider;
}

int GetJitterPhases(ID3D12Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return GetDefaultJitterPhases();
   std::scoped_lock lock(state->mutex);
   return state->record.last_jitter_phases;
}
} // namespace SR
} // namespace Effects
} // namespace Luma
