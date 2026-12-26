#include "Effects/SuperResolution/FfxCommon.hpp"

#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
namespace Luma {
namespace Effects {
namespace SR {
namespace FfxCommon {
void SetCreateValues(ffxCreateContextDescUpscale& desc, const SettingsData& settings)
{
   desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
   desc.maxUpscaleSize = {settings.output_width, settings.output_height};
   desc.maxRenderSize = settings.dynamic_resolution ? desc.maxUpscaleSize : FfxApiDimensions2D{settings.render_width, settings.render_height};
   if (settings.auto_exposure)
      desc.flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
   if (settings.hdr)
      desc.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
   if (settings.dynamic_resolution)
      desc.flags |= FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
   if (settings.inverted_depth)
      desc.flags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE;
   if (settings.mvs_jittered)
      desc.flags |= FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
#if DEVELOPMENT
   desc.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING | FFX_UPSCALE_ENABLE_DEBUG_VISUALIZATION;
#endif
}

void SetDispatchValues(ffxDispatchDescUpscale& desc, const SettingsData& settings, const DrawParams& params)
{
   desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
   desc.upscaleSize = {settings.output_width, settings.output_height};
   desc.renderSize = {params.render_width, params.render_height};
   desc.jitterOffset = {params.jitter_x, params.jitter_y};
   desc.motionVectorScale = {params.mvs_scale.x, params.mvs_scale.y};
   desc.preExposure = params.pre_exposure == 0.f ? 1.f : params.pre_exposure;
   desc.cameraFovAngleVertical = params.vert_fov;
   desc.cameraNear = settings.inverted_depth ? params.far_plane : params.near_plane;
   desc.cameraFar = settings.inverted_depth ? params.near_plane : params.far_plane;
   desc.viewSpaceToMetersFactor = 1.f;
   desc.reset = params.reset;
   desc.enableSharpening = params.user_sharpness >= 0.f;
   desc.sharpness = desc.enableSharpening ? params.user_sharpness : 0.f;
   desc.frameTimeDelta = (params.time_delta > 0.f ? params.time_delta : (1.f / 60.f)) * 1000.f;
#if DEVELOPMENT
   if (params.debug_view)
      desc.flags |= FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW;
#endif
}
} // namespace FfxCommon
} // namespace SR
} // namespace Effects
} // namespace Luma
#endif
