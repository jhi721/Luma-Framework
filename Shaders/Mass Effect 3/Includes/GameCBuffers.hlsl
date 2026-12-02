#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
#include "../../../Source/Core/includes/shader_types.h"
#endif

namespace CB
{
// User controls, drawn in DrawImGuiSettings (main.cpp) and read by the ME3 shaders. A C++/HLSL ABI: append,
// never reorder.
struct LumaGameSettings
{
   float Exposure;               // 1 = vanilla. Scene-referred multiplier, pre-grade.
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()"), inside the HDR display map, after the hue emulation, before the rolloff.
   float HighlightsDesaturation; // 0 = off (default). MacLeod-Boynton purity weight of the hue reference's whitening in the HDR display map.
   float Contrast;               // 1 = vanilla. Power of BT.709 relative luminance around mid gray, inside the HDR display map, after the hue emulation, before the rolloff.
   float VignetteIntensity;      // 1 = vanilla radial darkening, 0 = flat. The blue-tinted white point stays either way.
   float FilmGrainIntensity;     // 1 = vanilla grain amplitude, 0 = off. Only the grain perms read it.
   float Dithering;              // 0/1. Animated triangular output dither.
   float VideoAutoHDREnable;     // 0/1. Light PumboAutoHDR on Bink movies (Video_0xE41621CF). 0 = flat SDR at paper white.
   float VideoAutoHDRBoost;      // 0..1 highlight strength; peak = lerp(sRGB white, 250 nits, boost). 0 = off.
   float BloomIntensity;         // 1 = vanilla strength. Scales the Luma pyramid only.
   float LumaBloomEnable;        // 0/1. 1 = the Luma HDR pyramid replaces the game's bloom (the gather replacement stops writing it).
   float BloomThreshold;         // Luma_Bloom_impl.hlsl: the linear scene max channel where bloom starts. 1.0 = the game's bright-pass.
};

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// The motion vector fill's constants (Luma_ME3_MotionVectorFill.hlsl, b0), written by "FillMotionVectors" (ME2's layout)
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float2 depth_from_view;          // The projection's depth row: device depth = x + y / view depth (unread: ME3's fill takes 1 - scene alpha)
   float reactive_scale;
   float reactive_threshold;
   float reactive_enabled; // 0/1
   float padding;
};

// SMAA's metrics (Luma_SMAA_impl.hlsl, b1), written every SMAA frame by "RunSMAA"
struct SmaaMetrics
{
   float4 rt_metrics;        // (1/W, 1/H, W, H) at output resolution
   float4 predication;       // x = predication threshold scale: 2 with predication, 1 with a null predication texture (plain ULTRA 0.05)
   float4 subsample_indices; // SMAA T2x's jitter phase "SMAA.hlsl" @SUBSAMPLE_INDICES, 0 when the scene didn't jitter (unread without T2x)
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96); // The HLSL cbuffer's size
static_assert(sizeof(CB::SmaaMetrics) == 48);
#endif

#endif // LUMA_GAME_CB_STRUCTS
