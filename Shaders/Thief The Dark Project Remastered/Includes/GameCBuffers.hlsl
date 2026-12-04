#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../../Source/Core/includes/shader_types.h"
#endif

// Mirrors c++ name spaces.
namespace CB
{
// User controls, drawn in "DrawImGuiSettings" (main.cpp). The display map ones are read in "Includes/DisplayMap.hlsl".
struct LumaGameSettings
{
   float Exposure;               // 1 = vanilla. Multiplier on the scene in linear, before the display map (SDR too, before its clip).
   float Contrast;               // 1 = vanilla. Power around mid gray on BT.709 relative luminance, before the HDR display map.
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()": lerp(Y, rgb, s)), before the HDR display map.
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton purity weight of the hue reference's whitening.
   float Dithering;              // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR).
   float VideoAutoHDREnable;     // 0/1. PumboAutoHDR on the videos.
   float VideoAutoHDRBoost;      // 0..1. Video peak = lerp(1, 250 / 80, boost) x the game paper white (PumboAutoHDR's nits are relative to 80), at most the display peak.
};

// Define the game specific cbuffer (instance/pass) data here
struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// SMAA's metrics ("Luma_SMAA_impl.hlsl", VS and PS b1), written by "RunSMAA"
struct SmaaMetrics
{
   float4 rt_metrics;  // (1/W, 1/H, W, H) of the antialiased frame
   float4 predication; // x = predication threshold scale (2 with predication, 1 without); y = SMAA T2x subsample indices (0 for 1x); zw unused
};

// The SMAA predication signal's constants ("Luma_ThiefRemastered_DepthEdges.hlsl", b0)
struct DepthEdgesConstants
{
   float tolerance; // Plane deviation counted as a full edge, as a fraction of view depth
   float3 padding;
};

// The camera motion fill's constants ("Luma_ThiefRemastered_MotionVectorFill.hlsl", b0), written before the scene's first alpha blended motion
// vector draw and at the upscaler point
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's, column vectors
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float2 render_size;              // The scene's pixels
   float reactive_scale;            // The blended draws' reactivity, scaled (main.cpp "g_sr_reactive_scale")
   float reactive_threshold;        // Under it 0, over it 0.9; 0: the scaled reactivity, capped (see "WriteFsrMasks")
   float reactive_enabled;          // Not 0: the masks are written (Luma TAA or FSR with the reactive mask on)
   float padding;
};

// XeGTAO's and GT-VBAO's knobs ("Luma_ThiefRemastered_XeGTAO.hlsl", b1), written by "RunXeGTAO"
struct XeGTAOConstants
{
   float final_value_power;          // Visibility exponent (higher = darker)
   float radius_override;            // > 0 replaces the game's EffectRadius (view depth units)
   float debug_view;                 // Development only, legend in "../Includes/XeGTAO.hlsl"
   float noise_index;                // Frame % 64 with an upscaler, 0 otherwise
   float thin_occluder_compensation; // THIN_OCCLUDER_COMPENSATION (0 = the shared default)
   float3 padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::SmaaMetrics) == 32);
static_assert(sizeof(CB::DepthEdgesConstants) == 16);
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
static_assert(sizeof(CB::XeGTAOConstants) == 32);
#endif

#endif // LUMA_GAME_CB_STRUCTS
