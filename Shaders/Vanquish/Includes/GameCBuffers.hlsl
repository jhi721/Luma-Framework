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
struct LumaGameSettings
{
   float Dithering;              // 0/1. Animated triangular dither at output (Present_0x880A17D3) to break gradient banding.
   float Exposure;               // Gather_0x######## on the g_MulColor gain (linear scale), 1 = vanilla
   float Contrast;               // HDR, before the display map, 1 = vanilla
   float Saturation;             // HDR, before the display map, 1 = vanilla
   float HighlightsDesaturation; // HDR, purity toward the vanilla clip's reference, 0 = off
   float ColorGradingIntensity;  // Gather_0x########: 1 = vanilla, 0 = no curve, saturation or gradient
   float BloomIntensity;         // Gather_0x######## on the bloom it adds: 1 = vanilla, 0 = none
   float VideoAutoHDREnable;     // Copy_0x91A6C437: 0/1. 1 = light PumboAutoHDR on the Sofdec movies (HDR only).
   float VideoAutoHDRBoost;      // 0..1. Highlight-expansion strength; peak = lerp(sRGB white, 250 nits, boost). 0 = off.
};

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// The motion vector fill's constants (Luma_Vanquish_MotionVectorFill.hlsl, b0), written by "FillMotionVectors"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's (column vectors)
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float reactive_scale;
   float reactive_threshold;
   float reactive_enabled; // 0/1
   float3 padding;
};

} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
#endif

#endif // LUMA_GAME_CB_STRUCTS
