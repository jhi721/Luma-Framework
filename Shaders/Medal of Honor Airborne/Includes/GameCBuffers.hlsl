#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../../Source/Core/includes/shader_types.h"
#endif

// Mirrors c++ name spaces.
namespace CB
{
// The user's grade settings, drawn in "DrawImGuiSettings" (main.cpp) and read by "Luma_MOHA_Tonemap.hlsl" unless a field
// says otherwise. Saturation, HighlightsDesaturation and Contrast only act in the HDR display map and Dithering only with
// TONEMAP_TYPE >= 1, while Exposure and the bloom fields also act on the vanilla SDR path.
struct LumaGameSettings
{
   float Exposure;               // Multiplier, 1 = vanilla. Scene-referred, before the grade.
   float Saturation;             // 1 = vanilla. A scale of the RGB residual from relative luminance, inside the HDR display map.
   float HighlightsDesaturation; // 0 = off (default). How far the hue emulation's reference whitens highlights (MacLeod-Boynton purity).
   float BloomIntensity;         // 1 = default. Scales only the Luma pyramid: the game's glow shares a buffer with the DoF blur and is never scaled.
   float Contrast;               // 1 = vanilla. A power of relative luminance around mid gray, inside the HDR display map.
   float Dithering;              // 0/1 toggle. Animated triangular dither at output to break gradient banding.
   // Appended, never reordered: this struct is a C++/HLSL ABI mirror.
   float LumaBloomEnable;    // 0/1. 1 = the Luma multi-scale HDR pyramid replaces the game's bloom, which the gather replacement then stops writing.
   float BloomThreshold;     // The linear scene max channel where the bloom starts ("Luma_Bloom_impl.hlsl"). 1 matches the game's bright-pass, near 0 the whole scene glows.
   float VideoAutoHDREnable; // 0/1. 1 = a light PumboAutoHDR on the Bink movie pass ("Video_0x1AAC12AD", HDR only); 0 = flat SDR at paper white.
   float VideoAutoHDRBoost;  // 0..1. Highlight-expansion strength; peak = lerp(sRGB white, 250 nits, boost). 0 = off.
};

// Game specific cbuffer (instance/pass) data.
struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// The motion vector fill's constants (Luma_MOHA_MotionVectorFill.hlsl, b0), written by "EndScene"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float2 depth_from_view;          // The projection's depth row: device depth = x + y / view depth
   float reactive_scale;
   float reactive_threshold;
   float reactive_enabled;
   float padding;
};

// The DoF history's constants (Luma_MOHA_DOFHistory.hlsl, b0), written by "DrawDOFHistory"
struct DOFHistoryConstants
{
   float history_weight; // Weight of the current frame, 1 = no history
   float3 padding;
};

// SMAA's metrics (Luma_SMAA_impl.hlsl, VS+PS b1), written by "RunPostFinalGradeSMAA"
struct SmaaMetrics
{
   float4 rt_metrics;        // (1/W, 1/H, W, H) at output resolution
   float4 predication;       // x = predication threshold scale: 2 with predication, 1 with a null predication texture (plain ULTRA 0.05)
   float4 subsample_indices; // SMAA T2x's jitter phase "SMAA.hlsl" @SUBSAMPLE_INDICES, 0 when the scene didn't jitter (unread without T2x)
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96 && sizeof(CB::DOFHistoryConstants) == 16); // The HLSL cbuffers' sizes
static_assert(sizeof(CB::SmaaMetrics) == 48);
#endif

#endif // LUMA_GAME_CB_STRUCTS
