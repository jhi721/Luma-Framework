#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <expected>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Display/D3D11/D3D12Interop.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/SuperResolution/D3D11/D3D11Providers.hpp"
#include "Effects/SuperResolution/D3DRequest.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourcePool.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#if DEVELOPMENT
#include "Trace/D3D11/D3D11Capture.hpp"
#include "Trace/DebugDraw.hpp"
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace SR {
namespace {
template <typename ProviderT>
constexpr bool IS_BRIDGED = requires(ProviderT& provider) { provider.state.session; };

#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
using Backends = Providers::BridgeBackends;
#else
using Backends = Native::Backends;
#endif

struct DeviceState
{
   std::mutex mutex;
   bool initialized = false;
   bool released = false;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   std::shared_ptr<Bridge::Session> session;
   // `initialized` is for the providers of the helper, which can restart
   bool native_initialized = false;
#endif
   Backends backends;
   Record record;
   Fallback<D3D::Request> fallback{"D3D11"};
};

void RefreshCapabilities(DeviceState& state)
{
   Providers::ForEach(state.backends, [&]<typename ProviderT>(const ProviderT& provider) {
      Capabilities& known = state.record.capabilities[size_t(provider.type)];
      Capabilities capabilities = provider.state.capabilities;
      // These are the fallback's, which updates them at the next present
      capabilities.refusal = std::move(known.refusal);
      capabilities.retry_seconds = known.retry_seconds;
      known = std::move(capabilities);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
      if constexpr (IS_BRIDGED<ProviderT>)
      {
         known.prepared = state.session && Bridge::IsPrepared(*state.session, provider.type);
         known.preparing = state.session && Bridge::IsPreparing(*state.session, provider.type);
      }
#endif
   });
}

void EnsureInitialized(DeviceState& state, ID3D11Device* device)
{
   if (state.released || !device)
      return;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   // Before the helper, which may never start. A restart must not reset them.
   if (!state.native_initialized)
   {
      state.native_initialized = true;
      Providers::ForEach(state.backends, [&]<typename ProviderT>(ProviderT& provider) {
         if constexpr (!IS_BRIDGED<ProviderT>)
            Providers::Init(provider, device);
      });
      RefreshCapabilities(state);
      ChooseActiveProvider(state.record);
   }
   // Probe all capabilities again after a restart, even if no provider was initially available.
   if (!state.session)
      state.session = Bridge::CreateSession(device);
   if (!Bridge::Connected(*state.session))
   {
      // The helper is gone: until it's back, the providers left are the ones on the game's device
      if (state.initialized)
      {
         state.initialized = false;
         Providers::ForEach(state.backends, []<typename ProviderT>(ProviderT& provider) {
            if constexpr (IS_BRIDGED<ProviderT>)
               Deinit(provider.state);
         });
         RefreshCapabilities(state);
         ChooseActiveProvider(state.record);
      }
      if (!Bridge::Reconnect(*state.session, device))
         return;
   }
   if (!state.initialized)
      Providers::ForEach(state.backends, [&]<typename ProviderT>(ProviderT& provider) {
         if constexpr (IS_BRIDGED<ProviderT>)
            provider.state.session = state.session;
      });
#endif
   if (state.initialized)
      return;
   state.initialized = true;
   Providers::ForEach(state.backends, [&]<typename ProviderT>([[maybe_unused]] ProviderT& provider) {
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
      if constexpr (IS_BRIDGED<ProviderT>)
#endif
         Providers::Init(provider, device);
   });
   RefreshCapabilities(state);
   ChooseActiveProvider(state.record);
}

void ReleaseUnselected(DeviceState& state, ID3D11Device* device)
{
   const Type selected = state.record.active_provider;
   if (!CanReleaseUnselected(state.record))
      return;
   const bool released = Providers::ReleaseUnselected(state.backends, selected, Resources::Pool::GetOptions().idle_evict_frames, []<typename ProviderT>(ProviderT& provider) {
      // Those of the x86 helper share its process, which releases its own
      if constexpr (!IS_BRIDGED<ProviderT>)
         ReleaseResources(provider.state);
   });
   if (!released || (selected != Type::None && state.record.capabilities[size_t(selected)].requires_dx12_interop))
      return;
   using enum Display::D3D11::D3D12Interop::TextureSlot;
   if (auto* const interop = Display::D3D11::D3D12Interop::Find(device))
   {
      Display::D3D11::D3D12Interop::ReleaseTextures(*interop, std::array{Color, Exposure, Reactive, Transparency, Output});
      if (!FG::IsSelected())
         Display::D3D11::D3D12Interop::ReleaseTextures(*interop, std::array{Depth, MotionVectors});
   }
}

ID3D11Resource* EnsureUavOutput(ID3D11Device* device, ID3D11Resource* output_resource, bool& needs_copy_back)
{
   needs_copy_back = false;
   ComPtr<ID3D11Texture2D> tex;
   if (FAILED(output_resource->QueryInterface(IID_PPV_ARGS(&tex))))
      return nullptr;
   D3D11_TEXTURE2D_DESC desc = {};
   tex->GetDesc(&desc);
   if ((desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0)
      return output_resource;
   needs_copy_back = true;
   // The output's UAV stand-in, copied back after the draw
   using Resources::Allocator::Usage;
   const Resources::Allocator::TextureDesc uav_desc = {.name = "SR output UAV",
      .width = desc.Width,
      .height = desc.Height,
      .format = desc.Format,
      .usage = Usage::ShaderRead | Usage::UnorderedAccess | ((desc.BindFlags & D3D11_BIND_RENDER_TARGET) ? Usage::RenderTarget : Usage::None),
      .invalidation = Resources::Database::Invalidation::Idle};
   const std::optional<Resources::Allocator::D3D11::Texture> temp = Resources::Allocator::D3D11::Acquire(device, "sr_output_uav"_h, uav_desc);
   return temp ? temp->resource : nullptr;
}

D3D::Request GetRequest(ID3D11Device* device, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const DrawOverrides& overrides)
{
   const DeviceData* const data = Devices::Find(device);
   D3D::Request request = {.settings = BuildSettingsData(GetOptions(), data ? data->GetResolutions() : Devices::DefaultResolutions(), overrides), .context_type = uint32_t(context->GetType())};
   for (size_t i = 0; i < request.inputs.size(); i++)
   {
      ComPtr<ID3D11Texture2D> texture;
      ID3D11Resource* const resource = inputs.*INPUT_BINDINGS<ID3D11Resource>[i].field;
      if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture))))
         continue;
      D3D11_TEXTURE2D_DESC desc = {};
      texture->GetDesc(&desc);
      request.inputs[i] = {
         .format = desc.Format, .size = {desc.Width, desc.Height}, .mips_and_layers = {desc.MipLevels, desc.ArraySize}, .samples = desc.SampleDesc.Count, .flags = desc.BindFlags};
   }
   return request;
}

// FSR 3 reads no depth stencil. The games that convert it do so for the provider they're told of, which isn't the one of a try.
bool CanTry([[maybe_unused]] Type type, [[maybe_unused]] const D3D::Request& request)
{
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   return true; // Luma's side converts it
#else
   constexpr auto& bindings = INPUT_BINDINGS<int>;
   constexpr size_t DEPTH = std::ranges::find(bindings, &DrawInputs<int>::depth_buffer, &InputBinding<int>::field) - bindings.begin();
   return type != Type::Fsr3 || !Utils::Format::DXGI::IsDepthStencil(request.inputs[DEPTH].format);
#endif
}

#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
// Has the helper prepare the provider that is wanted now. Until it can draw, Luma TAA stands in: it's the active one after this.
void UpdatePreparation(DeviceState& state, ID3D11Device* device, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const D3D::Request& request, const DrawOverrides& overrides)
{
   Record& record = state.record;
   const auto now = std::chrono::steady_clock::now();
   const auto is_in_helper = [&](Type type) {
      return Providers::Visit(state.backends, type, []<typename ProviderT>(ProviderT&) { return IS_BRIDGED<ProviderT>; });
   };
   const Type wanted = state.fallback.FindToPrepare(record, request, now, is_in_helper);
   if (const std::optional<Prepared> draw = PrepareDraw(record, wanted, device, overrides))
   {
      std::expected<bool, Refusal> ready = Bridge::Prepare(*state.session, context, wanted, draw->settings, draw->params, inputs);
      if (!ready && !D3D::GetRefusal(device, ready.error()))
      {
         ready = false; // The game's device is lost
      }
      state.fallback.OnPrepared(record, wanted, request, ready, now, is_in_helper);
   }
   UpdateActiveProvider(record);
}
#endif

// With the provider that `record` has
Attempt Run(DeviceState& state, Record& record, Purpose purpose, ID3D11Device* device, ID3D11DeviceContext* context, DrawInputs<ID3D11Resource> inputs, const D3D::Request& request,
   const DrawOverrides& overrides)
{
   const std::optional<Prepared> prepared = PrepareDraw(record, record.active_provider, device, overrides);
   if (!prepared)
      return {.refusal = Refusal{"the draw is too small"}, .is_provider = false};
   if (purpose != Purpose::Draw && !CanTry(record.active_provider, request))
      return {.refusal = Refusal{"it can't read the depth that the game gives to another one"}};
   ID3D11Resource* const final_output = inputs.output_color;
   bool needs_copy_back = false;
   inputs.output_color = EnsureUavOutput(device, final_output, needs_copy_back);
   if (!inputs.output_color)
      return {.refusal = D3D::GetRefusal(device, Refusal{"the output's stand-in couldn't be made", true}), .is_provider = false};

   Luma::Draw::D3D11::StateStack gfx_stack{.mask = Luma::Draw::FULL_GRAPHICS};
   Luma::Draw::D3D11::StateStack cs_stack{.mask = Luma::Draw::COMPUTE};
   Hooks::Scope::Guard scope;
   Luma::Draw::D3D11::Save(context, gfx_stack);
   Luma::Draw::D3D11::Save(context, cs_stack);

   Attempt attempt;
   attempt.drew = Providers::Visit(state.backends, record.active_provider, [&]<typename ProviderT>(ProviderT& provider) {
      provider.state.refusal.reset();
      bool drew = UpdateSettings(provider.state, context, prepared->settings);
      if (drew)
      {
         drew = Evaluate(provider.state, context, inputs, prepared->params);
         record.last_jitter_phases = GetJitterPhases(provider.state); // Those of the helper come with its reply
      }
      attempt.refusal = D3D::GetRefusal(device, std::move(provider.state.refusal));
      if constexpr (!IS_BRIDGED<ProviderT>)
      {
         if (purpose != Purpose::Draw && attempt.refusal)
         {
            // Providers::ReleaseUnselected already ran for it. It runs again, for what the GPU still uses.
            ReleaseResources(provider.state);
            provider.unselected_frames = 0;
         }
      }
      return drew;
   });

   Luma::Draw::D3D11::Restore(context, gfx_stack);
   Luma::Draw::D3D11::Restore(context, cs_stack);
   if (purpose != Purpose::Draw && !attempt.drew)
      return attempt;

   if (attempt.drew && needs_copy_back)
   {
      context->CopyResource(final_output, inputs.output_color);
   }
   FinishDraw(record, device, *prepared, attempt.drew);
#if DEVELOPMENT
   if (Trace::DebugDraw::IsActive())
   {
      Trace::DebugDraw::CaptureSrPassD3D11(context, std::format("Super Resolution ({})", GetTypeName(record.active_provider)), inputs.source_color,
         inputs.depth_buffer, inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha, final_output);
   }
   if (Trace::Capture::IsCapturing())
   {
      Trace::Capture::D3D11::AddSrPass(context, DescribeDraw(record, *prepared, attempt.drew, needs_copy_back), inputs.source_color, inputs.depth_buffer,
         inputs.motion_vectors, inputs.exposure, inputs.bias_mask, inputs.transparency_alpha, final_output);
   }
#endif
   return attempt;
}
} // namespace

void D3D11::UpgradeFeatureLevels([[maybe_unused]] const D3D_FEATURE_LEVEL*& feature_levels, [[maybe_unused]] UINT& feature_level_count)
{
#if (defined(LUMA_USE_FSR) && LUMA_USE_FSR) || (defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE)
   // Required by FSR 3 on DX11. Only adds 11.1 at the front, never removes the game's levels;
   // D3D11Hooks hides the raised level from the game via GetFeatureLevel.
   // A null list doesn't include 11.1.
   static constexpr D3D_FEATURE_LEVEL DEFAULT_LEVELS_11_1[] = {
      D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0,
      D3D_FEATURE_LEVEL_9_3,
      D3D_FEATURE_LEVEL_9_2,
      D3D_FEATURE_LEVEL_9_1,
   };
   if (!feature_levels || feature_level_count == 0)
   {
      feature_levels = DEFAULT_LEVELS_11_1;
      feature_level_count = UINT(std::size(DEFAULT_LEVELS_11_1));
      return;
   }
   if (feature_levels[0] == D3D_FEATURE_LEVEL_11_0)
   {
      thread_local std::vector<D3D_FEATURE_LEVEL> levels;
      levels.assign(feature_levels, feature_levels + feature_level_count);
      levels.insert(levels.begin(), D3D_FEATURE_LEVEL_11_1);
      feature_levels = levels.data();
      feature_level_count = UINT(levels.size());
   }
#endif
}

void CreateDeviceObjects(ID3D11Device* device)
{
   if (!IsNeeded() || !device)
      return;
   Hooks::Lifetime::SetState<DeviceState>(device);
}

void ReleaseDeviceObjects(ID3D11Device* device)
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

void UpdateAtPresent(ID3D11Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   if (state->released)
      return;
   EnsureInitialized(*state, device);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   RefreshCapabilities(*state); // The user may have chosen another provider than the one the helper prepared
#endif
   const DeviceData* const data = Devices::Find(device);
   state->fallback.Update(state->record, data ? data->GetResolutions().output : Math::uint2{}, GetSelection(), std::chrono::steady_clock::now());
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   // Not a refusal: it starts again by its own rules, and what runs on the game's device does meanwhile
   if (const std::string status = Bridge::GetStatus(*state->session); !status.empty())
   {
      Providers::ForEach(state->backends, [&]<typename ProviderT>(const ProviderT& provider) {
         if constexpr (IS_BRIDGED<ProviderT>)
         {
            state->record.capabilities[size_t(provider.type)].refusal = status;
         }
      });
   }
#endif
   UpdateAtPresent(state->record, device);
   ReleaseUnselected(*state, device);
}

bool Draw(ID3D11DeviceContext* context, const DrawOverrides& overrides)
{
   if (!IsNeeded() || !Settings::IsEnabled() || !context)
      return false;
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   DeviceState* state = device ? Hooks::Lifetime::GetState<DeviceState>(device.Get()) : nullptr;
   if (!state)
      return false;

   std::scoped_lock lock(state->mutex);
   if (state->released)
      return false;
   EnsureInitialized(*state, device.Get());
   if (std::ranges::none_of(state->record.capabilities, &Capabilities::supported))
      return false;
   DrawInputs<ID3D11Resource> inputs;
   constexpr auto& bindings = INPUT_BINDINGS<ID3D11Resource>;
   std::array<ComPtr<ID3D11Resource>, bindings.size()> pinned;
   for (size_t i = 0; i < bindings.size(); ++i)
   {
      pinned[i] = Resources::Database::FindResource(device.Get(), bindings[i].key).resource;
      inputs.*bindings[i].field = pinned[i].Get();
   }
   if (!HasRequiredInputs(inputs))
      return false;
   const D3D::Request request = GetRequest(device.Get(), context, inputs, overrides);
   state->record.capabilities[size_t(Type::Fsr3)].can_try = CanTry(Type::Fsr3, request);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   UpdatePreparation(*state, device.Get(), context, inputs, request, overrides);
#endif
   return state->fallback.Draw(
      state->record, request, std::chrono::steady_clock::now(), [](Type) { return false; },
      [&](Record& record, Purpose purpose) { return Run(*state, record, purpose, device.Get(), context, inputs, request, overrides); });
}

Type GetActiveType(ID3D11Device* device)
{
   DeviceState* state = Hooks::Lifetime::GetState<DeviceState>(device);
   if (!state)
      return Type::None;
   std::scoped_lock lock(state->mutex);
   return state->record.active_provider;
}

int GetJitterPhases(ID3D11Device* device)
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
