#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
#include "../../../Source/Core/includes/shader_types.h"
#endif

namespace CB
{
// User controls, drawn in "DrawImGuiSettings" (main.cpp), read in "Includes/DisplayMap.hlsl"
struct LumaGameSettings
{
   float Exposure;               // 1 = vanilla. Multiplier on the frame in linear, before the display map.
   float Contrast;               // 1 = vanilla. Power around mid gray on BT.709 relative luminance, before the HDR display map.
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()": lerp(Y, rgb, s)), before the HDR display map.
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton purity weight of the hue reference's whitening.
   float Dithering;              // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR).
   float VideoAutoHDREnable;     // 0/1. Light PumboAutoHDR on the movies ("Video_0xE223E666_0x2AAF728C"), HDR only.
   float VideoAutoHDRBoost;      // 0..1. Movie peak = lerp(sRGB white, VIDEO_AUTO_HDR_PEAK_NITS, boost). 0 = off.
};

struct LumaGameData
{
   float Dummy;
};

// SMAA's metrics (Luma_SMAA_impl.hlsl, VS+PS b1), written by main.cpp's "DrawSMAAOnScene"
struct SmaaMetrics
{
   float4 rt_metrics;        // (1/W, 1/H, W, H)
   float4 predication;       // x = predication threshold scale: 2 with a predication mask, 1 with a null one (plain ULTRA 0.05)
   float4 subsample_indices; // SMAA T2x: the jitter phase's "SMAA.hlsl" @SUBSAMPLE_INDICES, 0 when the scene didn't jitter (1x)
};

// The motion vector fill's constants (Luma_REHD_MotionVectorFill.hlsl, b0), written by main.cpp's "FillMotionVectors"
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
static_assert(sizeof(CB::SmaaMetrics) == 48);
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
#endif

#endif // LUMA_GAME_CB_STRUCTS
