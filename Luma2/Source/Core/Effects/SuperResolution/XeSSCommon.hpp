#pragma once

#include "Effects/SuperResolution/SuperResolutionModule.hpp"

#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
#include <xess/xess.h>
#endif

// What XeSS is told on every graphics API
namespace Luma {
namespace Effects {
namespace SR {
namespace XeSSCommon {
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
inline bool Failed(xess_result_t result)
{
   return result < XESS_RESULT_SUCCESS; // Those above it are warnings
}

// For Refusal::can_heal. The other errors are about what it's asked for, or the driver's version.
inline bool CanHeal(xess_result_t result)
{
   return result == XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY || result == XESS_RESULT_ERROR_DEVICE || result == XESS_RESULT_ERROR_OPERATION_IN_PROGRESS ||
      result == XESS_RESULT_ERROR_UNKNOWN;
}

// The mode whose optimal input is the closest to the render resolution
xess_quality_settings_t SelectQuality(decltype(&xessGetOptimalInputResolution) get_optimal_resolution, xess_context_handle_t context, const SettingsData& settings);
// `exposure_texture`: not with auto exposure
uint32_t GetInitFlags(const SettingsData& settings, bool exposure_texture, bool responsive_mask);
#endif
int ComputeJitterPhases(const SettingsData& settings);
} // namespace XeSSCommon
} // namespace SR
} // namespace Effects
} // namespace Luma
