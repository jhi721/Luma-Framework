#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../../Source/Core/includes/shader_types.h"
#endif

// b1 of "Luma_SMAA_impl.hlsl" and "Luma_YLAD_SMAAPrep.hlsl"
#include "../../Includes/SMAAMetrics.hlsl"

// Mirrors c++ name spaces.
namespace CB
{
// User controls, drawn in "DrawImGuiSettings" (main.cpp). Contrast, Saturation, HighlightsDesaturation and the Video AutoHDR fields act on
// HDR displays only, the others on SDR displays too.
struct LumaGameSettings
{
   float Exposure;                     // 1 = vanilla. Scene multiplier, before the tonemap curve.
   float Contrast;                     // 1 = vanilla. Power of BT.709 relative luminance around mid gray (see "GammaCanvasDisplayMap").
   float Saturation;                   // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance (see "GammaCanvasDisplayMap").
   float HighlightsDesaturation;       // 0 = off. MacLeod-Boynton purity weight of the display map's whitening reference.
   float ColorGradingIntensity;        // 1 = vanilla, 0 = neutral. Strength of the LUTs and the Y'CbCr grade.
   float Dithering;                    // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR), last, in the present.
   float VideoAutoHDREnable;           // 0/1. PumboAutoHDR on the movies.
   float VideoAutoHDRBoost;            // 0..1. Video peak = lerp(SDR white, 250 nits, boost).
   float BloomIntensity;               // 1 = vanilla, 0 = none. Scales the bloom's add onto the scene (main.cpp, a blend factor).
   float VignetteIntensity;            // 1 = vanilla, 0 = none. fx_ldr_effect's vignette (LDREffect_0x########.ps_5_0.hlsl).
   float ChromaticAberrationIntensity; // 1 = vanilla, 0 = none. fx_ldr_effect's radial taps, pulled toward the pixel.
};

// b0 of "Luma_YLAD_MotionVectorDecode.hlsl": main.cpp "g_sr_reactive_scale" and "g_sr_reactive_threshold"
struct ReactiveConstants
{
   float scale;
   float threshold;
   float2 padding;
};

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};
} // namespace CB

#endif // LUMA_GAME_CB_STRUCTS
