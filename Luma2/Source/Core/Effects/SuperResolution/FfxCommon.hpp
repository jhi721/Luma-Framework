#pragma once

#include "Effects/SuperResolution/SuperResolutionModule.hpp"

#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
#include <ffx_api/ffx_api.h>
#include <ffx_api/ffx_upscale.h>

// What AMD's upscaler API (FSR 3 and 4) is told on every graphics API
namespace Luma {
namespace Effects {
namespace SR {
namespace FfxCommon {
// For Refusal::can_heal. The other errors are about what it's asked for, or the dll.
inline bool CanHeal(ffxReturnCode_t result)
{
   return result == FFX_API_RETURN_ERROR || result == FFX_API_RETURN_ERROR_RUNTIME_ERROR || result == FFX_API_RETURN_ERROR_MEMORY;
}

// Everything but the version, the backend and the message callback
void SetCreateValues(ffxCreateContextDescUpscale& desc, const SettingsData& settings);
// Everything but the command list and the resources
void SetDispatchValues(ffxDispatchDescUpscale& desc, const SettingsData& settings, const DrawParams& params);
} // namespace FfxCommon
} // namespace SR
} // namespace Effects
} // namespace Luma
#endif
