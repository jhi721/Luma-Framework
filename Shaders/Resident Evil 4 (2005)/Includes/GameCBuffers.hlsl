#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
#include "../../../Source/Core/includes/shader_types.h"
#endif

namespace CB
{
// User controls, drawn in "DrawImGuiSettings" (main.cpp). The display map ones are read in "Includes/DisplayMap.hlsl".
struct LumaGameSettings
{
   float Exposure;               // 1 = vanilla. Multiplier on the frame in linear, before the display map.
   float Contrast;               // 1 = vanilla. Power around mid gray on BT.709 relative luminance, before the HDR display map.
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()": lerp(Y, rgb, s)), before the HDR display map.
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton purity weight of the hue reference's whitening.
   float Dithering;              // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR).
   float VideoAutoHDREnable;     // 0/1. PumboAutoHDR on the Sofdec movies (HDR only).
   float VideoAutoHDRBoost;      // 0..1. Movie peak = lerp(sRGB white, VIDEO_AUTO_HDR_PEAK_NITS, boost). 0 = off.
   float BloomIntensity;         // 1 = vanilla. Scale of the bloom's weight in the bloom add.
   float ColorFilterStrength;    // 1 = vanilla, 0 = off. Lerp from the ungraded frame to the color filter's grade.
   float FrameBlending;          // 1 = vanilla, 0 = off. Scale of the previous output's weight (0.35) in the frame blend.
   float GameGammaCRT;           // 0/1. The frame is decoded with "kCRTGamma" instead of 2.2, before the display map.
   float WhitePointD93;          // 0/1. White moved from D65 to D93, see "kD65ToD93GainsBT709".
};

// The continuation of the bound color filter gradient, from main.cpp's "AnalyzeColorFilterGradient": the graded gray's BT.709
// relative luminance over the gray, both in linear light
struct LumaGameData
{
   float ColorFilterPivot;          // The gray the continuation starts from. FLT_MAX = none (no gradient read yet).
   float ColorFilterPivotLuminance; // The graded gray's relative luminance at the pivot
   float ColorFilterSlope;          // Its slope there
};

// SMAA's metrics (Luma_SMAA_impl.hlsl, VS+PS b1), written by main.cpp's "DrawSMAAOnScene"
struct SmaaMetrics
{
   float4 rt_metrics;  // (1/W, 1/H, W, H)
   float4 predication; // x = predication threshold scale: 2 with a predication mask, 1 with a null one (plain ULTRA 0.05)
};

// The SMAA predication signal's constants (Luma_RE4_DepthEdges.hlsl, b0)
struct DepthEdgesConstants
{
   float tolerance;   // The plane deviation counted as a full edge, as a fraction of view depth
   uint multisampled; // Which of the two depth views is bound
   float2 padding;
};

// The motion vector fill's constants (Luma_RE4_MotionVectorFill.hlsl, b0), written by main.cpp's "FillMotionVectors"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's (column vectors)
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float reactive_scale;            // The alpha blended draws' reactivity, scaled
   float reactive_threshold;        // Under it 0, over it 0.9; 0: the scaled reactivity, capped at 0.9
   float reactive_enabled;          // 0/1: the fill also writes the reactive and transparency & composition masks
   float3 padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::SmaaMetrics) == 32);
static_assert(sizeof(CB::DepthEdgesConstants) == 16);
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
#endif

#endif // LUMA_GAME_CB_STRUCTS
