#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
#include "../../../Source/Core/includes/shader_types.h"
#endif

namespace CB
{
// Shared with main.cpp. Exposure, ColorGradingIntensity, BloomIntensity, VignetteIntensity and FilmGrainIntensity act in SDR and
// HDR; Contrast, Saturation and HighlightsDesaturation only on the HDR display path; Dithering in both compose passes.
struct LumaGameSettings
{
   float RCASSharpness;          // 0 = off. RCAS on the scene in compose, before grain and GUI.
   float Exposure;               // 1 = vanilla. Multiplies the scene before the tone curve.
   float Contrast;               // 1 = vanilla. Power of relative luminance around mid gray, before the display map's rolloff.
   float Saturation;             // 1 = vanilla. Scales the linear RGB residual from relative luminance, before the rolloff.
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton whitening of highlights above 1.5 (BT.2020 max channel), see "GammaCanvasDisplayMap".
   float ColorGradingIntensity;  // 1 = vanilla. Blends the grade (TintColor.w saturation + LUT) with its input code.
   float BloomIntensity;         // 1 = vanilla, 0 = none. Scales the tonemap's BloomAmount and BloomBoost; above 1 the excess is added on top of the vanilla blend.
   float VignetteIntensity;      // 1 = vanilla, 0 = none. Scales the tonemap's VignetteAmount.
   float FilmGrainIntensity;     // 1 = vanilla, 0 = off. Scales the compose's NoiseLevel.
   float Dithering;              // 0/1. Output dither in the compose passes; replaces the vanilla SDR Bayer dither.
   float VideoAutoHDREnable;     // 0/1. AutoHDR on the fullscreen Bink movies (HDR only).
   float VideoAutoHDRBoost;      // 0-1. Video AutoHDR peak, from SDR white to its maximum.
   float HideGameplayUI;         // 0/1. The scene compose skips the GUI layer (menus keep it). Not saved.
};

struct LumaGameData
{
   float Dummy;
};
} // namespace CB

#endif // LUMA_GAME_CB_STRUCTS
