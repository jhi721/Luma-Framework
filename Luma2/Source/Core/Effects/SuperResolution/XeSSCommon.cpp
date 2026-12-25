#include "Effects/SuperResolution/XeSSCommon.hpp"

#include <climits>
#include <cmath>
#include <cstdlib>

namespace Luma {
namespace Effects {
namespace SR {
namespace XeSSCommon {
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
xess_quality_settings_t SelectQuality(decltype(&xessGetOptimalInputResolution) get_optimal_resolution, xess_context_handle_t context, const SettingsData& settings)
{
   if (settings.dynamic_resolution)
      return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
   xess_quality_settings_t quality = XESS_QUALITY_SETTING_AA;
   if (settings.render_width >= settings.output_width && settings.render_height >= settings.output_height)
      return quality;
   const xess_2d_t output = {.x = settings.output_width, .y = settings.output_height};
   int best_delta = INT_MAX;
   for (int i = XESS_QUALITY_SETTING_ULTRA_PERFORMANCE; i < XESS_QUALITY_SETTING_AA; i++)
   {
      xess_2d_t optimal = {}, min = {}, max = {};
      if (Failed(get_optimal_resolution(context, &output, xess_quality_settings_t(i), &optimal, &min, &max)))
         continue;
      const int delta = std::abs(int(optimal.x) - int(settings.render_width)) + std::abs(int(optimal.y) - int(settings.render_height));
      if (delta < best_delta)
      {
         best_delta = delta;
         quality = xess_quality_settings_t(i);
      }
   }
   return quality;
}

uint32_t GetInitFlags(const SettingsData& settings, bool exposure_texture, bool responsive_mask)
{
   uint32_t flags = 0;
   if (settings.inverted_depth)
      flags |= XESS_INIT_FLAG_INVERTED_DEPTH;
   if (settings.mvs_jittered)
      flags |= XESS_INIT_FLAG_JITTERED_MV;
   if (settings.auto_exposure)
      flags |= XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
   if (exposure_texture)
      flags |= XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE;
   if (responsive_mask)
      flags |= XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;
   if (!settings.hdr)
      flags |= XESS_INIT_FLAG_LDR_INPUT_COLOR;
   return flags;
}
#endif

int ComputeJitterPhases(const SettingsData& settings)
{
   if (settings.render_width == 0)
      return GetDefaultJitterPhases();
   const float scale = float(settings.output_width) / float(settings.render_width);
   return int(std::ceil(float(GetDefaultJitterPhases()) * scale * scale));
}
} // namespace XeSSCommon
} // namespace SR
} // namespace Effects
} // namespace Luma
