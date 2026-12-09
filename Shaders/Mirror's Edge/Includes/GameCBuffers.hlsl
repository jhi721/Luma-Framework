#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../../Source/Core/includes/shader_types.h"
#endif

#include "../../Includes/SMAAMetrics.hlsl"

// Mirrors c++ name spaces.
namespace CB
{
// User controls, drawn in "DrawImGuiSettings" (main.cpp) and read by the two canvas grades (Includes/Tonemap.hlsl and its callers)
// unless noted.
// Exposure, ColorGradingIntensity and Dithering act on the vanilla SDR path too, the other grade fields on the HDR path only.
struct LumaGameSettings
{
   float Exposure;               // 1 = vanilla. Multiplier on the scene, before the grade.
   float Contrast;               // 1 = vanilla. Power of BT.709 relative luminance around mid gray (see "GammaCanvasDisplayMap").
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance (see "GammaCanvasDisplayMap").
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton purity weight of the hue reference's whitening (see "GammaCanvasDisplayMap").
   float ColorGradingIntensity;  // 1 = vanilla, 0 = neutral. Strength of TdToneMapping's per-channel color curves.
   float Dithering;              // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR).
   float VideoAutoHDREnable;     // 0/1. PumboAutoHDR on the Bink passes (Video_0xE41621CF_*.ps_5_0.hlsl).
   float VideoAutoHDRBoost;      // 0..1. Video peak = lerp(SDR white, 250 nits, boost).
   float BloomIntensity;         // 1 = vanilla, 0 = none. Scales the bloom term of the DOF/bloom gather (DOFAndBloomGather_*.ps_5_0.hlsl).
};

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// The motion vector fill's constants (Luma_ME_MotionVectorFill.hlsl, b0), written by "FillMotionVectors"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float2 depth_from_view;          // The projection's depth row: device depth = x + y / view depth
   float reactive_scale;
   float reactive_threshold;
   float reactive_enabled; // 0/1
   float padding;
};

// The SMAA predication signal's constants (Luma_ME_DepthExtract.hlsl, b0)
struct DepthExtractConstants
{
   float tolerance; // Plane deviation counted as a full edge, as a fraction of view depth
   float3 padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96); // The HLSL cbuffers' sizes
static_assert(sizeof(CB::DepthExtractConstants) == 16);
#endif

#endif // LUMA_GAME_CB_STRUCTS
