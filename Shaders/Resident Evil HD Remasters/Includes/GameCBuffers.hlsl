#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
#include "../../../Source/Core/includes/shader_types.h"
#endif
#include "../../Includes/SMAAMetrics.hlsl"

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
   float ColorGradingIntensity;  // 1 = vanilla, 0 = neutral. Scales the color correct's own weight ("ColorCorrect_*").
   float FilmGrainIntensity;     // 1 = vanilla, 0 = off. Scales the TV noise's BT.601 Y and color difference grain, on the decoded frame ("TVNoise_*").
   float BloomIntensity;         // 1 = vanilla, 0 = none. Scales the bloom term of the bloom add ("BloomAdd_*").
};

struct LumaGameData
{
   float Dummy;
};

// The motion vector fill's constants (Luma_REHD_MotionVectorFill.hlsl, b0), written by main.cpp's "FillMotionVectors"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's (column vectors)
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float reactive_scale;            // The alpha blended draws' reactivity, scaled
   float reactive_threshold;        // Under it 0, over it 0.9; 0: the scaled reactivity, capped at 0.9
   float reactive_enabled;          // 0/1: the fill also writes the reactive and transparency & composition masks
   float2 viewport_size;            // The scene's viewport (RE0: a top left part of the target), the camera motion's NDC
   float to_target_uv;              // 0/1: the scene's last fill scales every motion vector from the viewport's UV to the target's
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
#endif

#endif // LUMA_GAME_CB_STRUCTS
