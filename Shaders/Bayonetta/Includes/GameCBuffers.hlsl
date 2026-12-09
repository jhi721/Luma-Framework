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
   float VideoAutoHDREnable;     // Video_0xC60649FD_0xED0DA20F: 0/1. 1 = light PumboAutoHDR on the Sofdec movies (HDR only).
   float VideoAutoHDRBoost;      // 0..1. Highlight-expansion strength; peak = lerp(sRGB white, 250 nits, boost). 0 = off.
   float Exposure;               // Grade_0x719339A9_0x3BE8E47F / GradeLuma_0xB7A08D4A_0x2D4416C4 on the g_MatrialColor gain (linear scale), 1 = vanilla
   float Contrast;               // HDR (Copy_0x91A6C437_0x7584B641), before the display map, 1 = vanilla
   float Saturation;             // HDR, before the display map, 1 = vanilla
   float HighlightsDesaturation; // HDR, purity toward the vanilla clip's reference, 0 = off
   float ColorGradingIntensity;  // Grade_0x719339A9_0x3BE8E47F / GradeLuma_0xB7A08D4A_0x2D4416C4: 1 = vanilla, 0 = no curve, saturation or gradient
   float BloomIntensity;         // Copy_0x91A6C437_0x7584B641 on the bloom composite: 1 = vanilla, 0 = none
};

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// XeGTAO's runtime knobs (Luma_Bayonetta_XeGTAO.hlsl, b9), written by "RunXeGTAO"
struct GTAOKnobs
{
   float final_value_power;    // Darkness dial (higher = darker)
   float depth_scale;          // View depth divisor (game units -> ~meters)
   float radius_override;      // > 0 overrides EFFECT_RADIUS (view units after depth_scale)
   float debug_view;           // DEVELOPMENT debug view (legend in the shared "XeGTAO.hlsl"), shown alone by Luma_Bayonetta_XeGTAOApply.hlsl
   float2 viewport_pixel_size; // 1 / the depth's size
   float noise_index;          // XeGTAO's temporal noise: frame % 64 while an upscaler accumulates the AO, else 0
   float camera_affine_row;    // b4's first row of the prepass draw's affine view transform (3 rows)
   float camera_matrix_row;    // b4's first row of the same transform followed by the projection (4 rows)
   float3 padding;
};

// The motion vector fill's constants (Luma_Bayonetta_MotionVectorFill.hlsl, b0), written by "FillMotionVectors"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float reactive_scale;
   float reactive_threshold;
   float reactive_enabled; // 0/1
   float3 padding;
};

// The AO history's constants ("LumaGTAOTemporal" in the shared "XeGTAOTemporal.hlsl", b10), written by "RunXeGTAO"
struct GTAOTemporalConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float history_weight;            // 0 restarts the history
   float padding;
};

// The SMAA predication signal's constants (Luma_Bayonetta_DepthEdges.hlsl, b0)
struct DepthEdgesConstants
{
   float tolerance;     // Plane deviation counted as a full edge, as a fraction of view depth
   float2 scene_origin; // The scene rect's origin on the canvas
   float padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::GTAOKnobs) == 48); // The HLSL cbuffers' sizes
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
static_assert(sizeof(CB::GTAOTemporalConstants) == 80);
static_assert(sizeof(CB::DepthEdgesConstants) == 16);
#endif

#endif // LUMA_GAME_CB_STRUCTS
