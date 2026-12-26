#include "Effects/SuperResolution/D3D12/D3D12SuperResolution.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Effects/SuperResolution/D3D12/D3D12Dlss.hpp"
#include "Effects/SuperResolution/D3D12/D3D12FfxFsr.hpp"
#include "Effects/SuperResolution/D3D12/D3D12LumaTaa.hpp"
#include "Effects/SuperResolution/D3D12/D3D12XeSS.hpp"
#include "Effects/SuperResolution/D3DRequest.hpp"
#include "Effects/SuperResolution/SuperResolutionProviders.hpp"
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

using DlssProvider = Providers::Provider<Type::Dlss, D3D12::Dlss::State, &D3D12::Dlss::Init>;
using Fsr3Provider = Providers::Provider<Type::Fsr3, D3D12::FfxFsr::State, [](D3D12::FfxFsr::State& state, ID3D12Device* device) {
   return D3D12::FfxFsr::Init(state, device, false);
}>;
using Fsr4Provider = Providers::Provider<Type::Fsr4, D3D12::FfxFsr::State, [](D3D12::FfxFsr::State& state, ID3D12Device* device) {
   return D3D12::FfxFsr::Init(state, device, true);
}>;
using XeSSProvider = Providers::Provider<Type::XeSS, D3D12::XeSS::State, &D3D12::XeSS::Init>;
using LumaTaaProvider = Providers::Provider<Type::LumaTaa, D3D12::LumaTaa::State, &D3D12::LumaTaa::Init>;
// FSR 4 must establish AMD spoofing before FSR 3's first query into the shared upscaler DLL.
using Backends = Providers::Set<DlssProvider, Fsr4Provider, Fsr3Provider, XeSSProvider, LumaTaaProvider>;

struct DeviceState
{
   std::mutex mutex;
   bool initialized = false;
   bool released = false;
   Backends backends;
   Record record;
   Fallback<D3D::Request> fallback{"D3D12"};
};

void EnsureInitialized(DeviceState& state, ID3D12Device* device)
{
   if (state.initialized || state.released || !device)
      return;
   state.initialized = true;
   Providers::ForEach(state.backends, [&](auto& provider) {
      Providers::Init(provider, device);
      state.record.capabilities[size_t(provider.type)] = provider.state.capabilities;
   });
   ChooseActiveProvider(state.record);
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

D3D::Request GetRequest(ID3D12Device* device, ID3D12GraphicsCommandList* command_list, const Snapshots& snapshots, const DrawOverrides& overrides)
{
   const DeviceData* const data = Devices::Find(device);
   D3D::Request request = {
      .settings = BuildSettingsData(GetOptions(), data ? data->GetResolutions() : Devices::DefaultResolutions(), overrides), .context_type = uint32_t(command_list->GetType())};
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
   std::vector<D3D12_RESOURCE_BARRIER> pre_barriers;
   pre_barriers.reserve(BINDINGS.size());
   for (size_t i = 0; i < BINDINGS.size(); ++i)
   {
      const auto& entry = snapshots[i];
      if (BINDINGS[i].usage != InputUsage::Output && !(entry.state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
         TransitionIfNeeded(pre_barriers, entry.resource.Get(), entry.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
   }
   if (!needs_copy_back)
      TransitionIfNeeded(pre_barriers, final_output, output_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

   Hooks::Scope::Guard scope;
   if (!pre_barriers.empty())
      command_list->ResourceBarrier(UINT(pre_barriers.size()), pre_barriers.data());

   Attempt attempt;
   attempt.drew = Providers::Visit(state.backends, record.active_provider, [&](auto& provider) {
      provider.state.refusal.reset();
      bool drew = UpdateSettings(provider.state, command_list, prepared->settings);
      if (drew)
      {
         record.last_jitter_phases = GetJitterPhases(provider.state);
         drew = Evaluate(provider.state, command_list, inputs, prepared->params);
      }
      attempt.refusal = D3D::GetRefusal(device, std::move(provider.state.refusal));
      if (purpose != Purpose::Draw && attempt.refusal)
      {
         ReleaseResources(provider.state); // Providers::ReleaseUnselected already ran for it
      }
      return drew;
   });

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
   const DeviceData* const data = Devices::Find(device);
   state->fallback.Update(state->record, data ? data->GetResolutions().output : Math::uint2{}, GetSelection(), std::chrono::steady_clock::now());
   UpdateAtPresent(state->record, device);
   // A command list keeps what it still uses of the released provider
   if (CanReleaseUnselected(state->record))
   {
      Providers::ReleaseUnselected(state->backends, state->record.active_provider, Resources::Pool::GetOptions().idle_evict_frames, [](auto& provider) { ReleaseResources(provider.state); });
   }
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
   EnsureInitialized(*state, device.Get());
   if (std::ranges::none_of(state->record.capabilities, &Capabilities::supported))
      return false;
   Snapshots snapshots;
   Resources::Database::D3D12::ReferenceResources(command_list, device.Get(), INPUT_KEYS, snapshots);
   for (size_t i = 0; i < BINDINGS.size(); ++i)
   {
      if (BINDINGS[i].usage != InputUsage::Optional && !snapshots[i].resource)
         return false;
   }
   const D3D::Request request = GetRequest(device.Get(), command_list, snapshots, overrides);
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
