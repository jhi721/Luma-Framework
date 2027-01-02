#pragma once

#include <chrono>
#include <expected>
#include <optional>
#include <string>
#include <utility>

#include "Effects/SuperResolution/SuperResolutionFallback.hpp"
#include "Effects/SuperResolution/SuperResolutionProviders.hpp"

// Shared by the modules for the providers that run in the 64 bit helper (Vulkan only uses some of it). `DeviceState` is the module's: its `session` is the
// client's, whose functions are found by it. Called with the state's lock held.
namespace Luma::Effects::SR::Bridge {
template <typename ProviderT>
constexpr bool IS_BRIDGED = requires(ProviderT& provider) { provider.state.session; };

template <typename Backends>
bool IsBridged(Backends& backends, Type type)
{
   return Providers::Visit(backends, type, []<typename ProviderT>(ProviderT&) { return IS_BRIDGED<ProviderT>; });
}

template <typename DeviceState>
void RefreshCapabilities(DeviceState& state)
{
   Providers::ForEach(state.backends, [&]<typename ProviderT>(const ProviderT& provider) {
      Capabilities& known = state.record.capabilities[size_t(provider.type)];
      Capabilities capabilities = provider.state.capabilities;
      // These are the fallback's, which updates them at the next present
      capabilities.refusal = std::move(known.refusal);
      capabilities.retry_seconds = known.retry_seconds;
      known = std::move(capabilities);
      if constexpr (IS_BRIDGED<ProviderT>)
      {
         known.prepared = state.session && IsPrepared(*state.session, provider.type);
         known.preparing = state.session && IsPreparing(*state.session, provider.type);
      }
   });
}

// `create_session` is called until it returns one
template <typename DeviceState, typename Device, typename CreateSession>
void EnsureInitialized(DeviceState& state, Device* device, CreateSession&& create_session)
{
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
      state.session = create_session();
   if (!state.session)
      return;
   if (!Connected(*state.session))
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
      if (!Reconnect(*state.session, device))
         return;
   }
   if (state.initialized)
      return;
   state.initialized = true;
   Providers::ForEach(state.backends, [&]<typename ProviderT>(ProviderT& provider) {
      if constexpr (IS_BRIDGED<ProviderT>)
      {
         provider.state.session = state.session;
         Providers::Init(provider, device);
      }
   });
   RefreshCapabilities(state);
   ChooseActiveProvider(state.record);
}

// Has the helper prepare the provider that is wanted now, with `prepare`: std::expected<bool, Refusal>(Type, const Prepared&). Until it can draw, Luma TAA
// stands in: it's the active one after this.
template <typename DeviceState, typename Device, typename Request, typename Prepare>
void UpdatePreparation(DeviceState& state, Device* device, const Request& request, const DrawOverrides& overrides, Prepare&& prepare)
{
   Record& record = state.record;
   const auto now = std::chrono::steady_clock::now();
   const auto is_in_helper = [&](Type type) { return IsBridged(state.backends, type); };
   const Type wanted = state.fallback.FindToPrepare(record, request, now, is_in_helper);
   if (wanted != Type::None)
      state.helper_unused_frames = 0; // A refused provider is asked again before "GetWantedType" returns it
   if (const std::optional<Prepared> draw = PrepareDraw(record, wanted, device, overrides))
   {
      std::expected<bool, Refusal> ready = prepare(wanted, *draw);
      if (!ready && FAILED(device->GetDeviceRemovedReason()))
      {
         ready = false; // The game's device is lost
      }
      state.fallback.OnPrepared(record, wanted, request, ready, now, is_in_helper);
   }
   UpdateActiveProvider(record);
}

// Call it at each present where CanReleaseUnselected is true. Returns whether the helper has to release its memory, as none of its providers was active, wanted or
// prepared for `frames`. The helper may be busy, so this stays true until one of them is.
template <typename DeviceState>
bool UpdateUnused(DeviceState& state, uint32_t frames)
{
   const Type wanted = GetWantedType(GetProvider(), state.record.capabilities);
   if (IsBridged(state.backends, state.record.active_provider) || IsBridged(state.backends, wanted))
      state.helper_unused_frames = 0;
   else if (state.helper_unused_frames < frames)
      ++state.helper_unused_frames;
   return state.session && frames && state.helper_unused_frames >= frames;
}

// At the present, after the fallback's update. Not a refusal: the helper starts again by its own rules, and what runs on the game's device does meanwhile.
template <typename DeviceState>
void SetStatus(DeviceState& state, const std::string& status)
{
   if (status.empty())
      return;
   Providers::ForEach(state.backends, [&]<typename ProviderT>(const ProviderT& provider) {
      if constexpr (IS_BRIDGED<ProviderT>)
      {
         state.record.capabilities[size_t(provider.type)].refusal = status;
      }
   });
}
} // namespace Luma::Effects::SR::Bridge
