#pragma once

#include <cstdint>

#include "Common/Math.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
#include <nvsdk_ngx_defs.h>
#endif

struct NVSDK_NGX_Parameter;

namespace Luma {
namespace Effects {
namespace SR {
namespace DlssCommon {
inline constexpr const char* PROJECT_ID = "d8238c51-1f2f-438d-a309-38c16e33c716";
inline constexpr const char* ENGINE_VERSION = "1.0";

#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
// For Refusal::can_heal. The other errors are about what it's asked for, the driver's version or the game's right to it.
inline bool CanHeal(NVSDK_NGX_Result result)
{
   return result == NVSDK_NGX_Result_Fail || result == NVSDK_NGX_Result_FAIL_PlatformError || result == NVSDK_NGX_Result_FAIL_OutOfGPUMemory;
}
#endif

int SelectPerfQualityMode(NVSDK_NGX_Parameter* capabilities, const SettingsData& settings);
// What a feature is made for. With a dynamic resolution the presets L and M would grow at a larger frame, which stalls it (guide 3.2.2.1).
Math::uint2 GetCreateSize(const SettingsData& settings);
int BuildCreateFlags(const SettingsData& settings);
void ApplyRuntimeParams(NVSDK_NGX_Parameter* runtime_params, const SettingsData& settings);
int ComputeJitterPhases(const SettingsData& settings);
} // namespace DlssCommon
} // namespace SR
} // namespace Effects
} // namespace Luma
