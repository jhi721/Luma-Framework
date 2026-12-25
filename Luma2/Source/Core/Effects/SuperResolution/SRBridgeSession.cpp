#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE

#include "Effects/SuperResolution/SRBridgeSession.hpp"

#include <algorithm>

#include "Log/Log.hpp"
#include "System/Modules.hpp"

namespace Luma::Effects::SR::Bridge {
static_assert(TYPE_COUNT == PROVIDERS);

bool Attempts::CanStart()
{
   if (GetTickCount64() < retry_after)
      return false;
   // Wine can't open a D3D fence of another process: the import hangs or crashes
   if (System::Modules::IsWine())
   {
      Log::Info("SR bridge: DLSS, FSR and XeSS need Windows in a 32-bit game");
      retry_after = ULLONG_MAX;
      return false;
   }
   return true;
}

void Attempts::OnStartFailed()
{
   retry_after = GetTickCount64() + (5000ULL << (std::min<uint32_t>)(failed_starts++, 4));
}

void Attempts::OnOtherVersion()
{
   other_version = true;
   retry_after = ULLONG_MAX;
}

void Attempts::OnFrameFailed()
{
   const ULONGLONG backoff = (std::min<ULONGLONG>)(15000, 1000ULL << (std::min<uint32_t>)(failed_frames, 4));
   ++failed_frames;
   Log::Warning("SR bridge: frame failed, retrying helper in {} ms", backoff);
   retry_after = GetTickCount64() + backoff;
}

Capabilities GetCapabilities(const Message& message, Type type)
{
   const ProviderInfo& info = message.providers[size_t(type)];
   // Interop runs entirely in the helper, never on the game's device
   return {info.initialized != 0, info.supported != 0, info.automatic != 0, info.minimum, info.version, info.models, false};
}

void SetFrame(Message& message, Type type, const SettingsData& settings, const DrawParams& params)
{
   message.provider = uint32_t(type);
   message.settings = {settings.output_width, settings.output_height, settings.render_width, settings.render_height, settings.dynamic_resolution, settings.hdr,
      settings.inverted_depth, settings.mvs_jittered, settings.auto_exposure, settings.render_preset, settings.firefly_swatter, uint32_t(settings.fsr4_model)};
   message.frame_index = params.frame_index;
   message.frame = {params.render_width, params.render_height, params.jitter_x, params.jitter_y, params.mvs_scale.x, params.mvs_scale.y,
      params.vert_fov, params.near_plane, params.far_plane, params.pre_exposure, params.time_delta, params.reset, params.user_sharpness, params.fsr_velocity_factor, params.debug_view};
}
} // namespace Luma::Effects::SR::Bridge
#endif
