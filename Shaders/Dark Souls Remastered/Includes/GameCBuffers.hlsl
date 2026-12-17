#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../../Source/Core/includes/shader_types.h"
#endif

// Mirrors c++ name spaces.
namespace CB
{
// User controls, drawn in "DrawImGuiSettings" (main.cpp) and read by the tonemap variants (Includes/Tonemap.hlsl), the depth of
// field composite, the present and the Bink pass. Exposure, ColorGradingIntensity, BloomIntensity, Dithering, DoFStrength and
// FilmGrainIntensity act on SDR displays too, the other fields on HDR displays only.
struct LumaGameSettings
{
   float Exposure;               // 1 = vanilla. Multiplier on the auto exposure factor (the scene scale in the variants without a curve).
   float Contrast;               // 1 = vanilla. Power of BT.709 relative luminance around mid gray (see "GammaCanvasDisplayMap").
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance (see "GammaCanvasDisplayMap").
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton purity weight of the hue reference's whitening (see "TonemapToCanvas").
   float ColorGradingIntensity;  // 1 = vanilla, 0 = neutral. Strength of the encoded-space affine grade (c62).
   float BloomIntensity;         // 1 = vanilla, 0 = none. Scales the bloom (t1) term of the tonemap's scene sum.
   float Dithering;              // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR), last, in the present.
   float VideoAutoHDREnable;     // 0/1. PumboAutoHDR on the Bink pass (Video_0xBFAEA516.ps_4_0.hlsl).
   float VideoAutoHDRBoost;      // 0..1. Video peak = lerp(SDR white, 250 nits, boost).
   float DoFStrength;            // 1 = vanilla, 0 = none. Scales the depth of field's circle of confusion (DoF_0xDFCB6E8B.ps_5_0.hlsl).
   float FilmGrainIntensity;     // 0 = off. Strength of Luma's film grain (see "ApplyLumaFilmGrain").
};

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};
} // namespace CB

#endif // LUMA_GAME_CB_STRUCTS
