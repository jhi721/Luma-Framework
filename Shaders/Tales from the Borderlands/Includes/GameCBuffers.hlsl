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
// User controls, drawn in "DrawImGuiSettings" (main.cpp) and read by "DisplayMapCanvas" (Includes/TFTB_DisplayMap.hlsl) unless noted.
// "PostCurveExtension" is derived, not a control.
struct LumaGameSettings
{
   float Exposure;               // 1 = vanilla. Multiplier on the scene in linear, before the display map (SDR too, with TONEMAP_TYPE >= 1).
   float Contrast;               // 1 = vanilla. Power around mid gray on BT.709 relative luminance, before the HDR display map.
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()": lerp(Y, rgb, s)), before the HDR display map.
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton purity weight of the hue reference's whitening.
   float Dithering;              // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR).
   float PostCurveExtension;     // 0/1, set from TONEMAP_TYPE and the HDR display mode in "OnPresent". Read by the patched post shaders only (PostCurvePatch.h).
   float VideoAutoHDREnable;     // 0/1. PumboAutoHDR on the Bink videos (TFTB_Video).
   float VideoAutoHDRBoost;      // 0..1. Video peak boost ("VideoAutoHDR", Includes/Common.hlsl).
};

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// The predication mask's compute pass (Luma_TFTB_DepthEdges.hlsl, b0)
struct DepthEdgesConstants
{
   float tolerance; // Plane deviation counted as a full edge, as a fraction of view depth
   float3 padding;
};

// The motion vector fill's constants (Luma_TFTB_MotionVectorFill.hlsl, b0), written by "FillMotionVectors"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's (column vectors)
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float reactive_scale;
   float reactive_threshold;
   float reactive_enabled; // 0/1
   float3 padding;
};

// The game's linear depth de-jitter (Luma_TFTB_DepthDejitter.hlsl, b0), written by "DejitterLinearDepth"
struct DepthDejitterConstants
{
   float2 jitter; // This frame's projection jitter as applied, pixels (+y down)
   float2 padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::DepthEdgesConstants) == 16);
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
static_assert(sizeof(CB::DepthDejitterConstants) == 16);
#endif

#endif // LUMA_GAME_CB_STRUCTS
