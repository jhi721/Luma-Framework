#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../../Source/Core/includes/shader_types.h"
#endif

#include "../../Includes/SMAAMetrics.hlsl" // "predication.y": the frame's encoding, 1 sRGB, 0 gamma 2.2

// Mirrors c++ name spaces.
namespace CB
{
// User controls, drawn in DrawImGuiSettings (main.cpp). The display map ones are read in Includes/DS_DisplayMap.hlsl.
struct LumaGameSettings
{
   float Exposure;               // 1 = vanilla. Multiplier on the scene in linear, before the display map (SDR too, before its clip).
   float Contrast;               // 1 = vanilla. Power around mid gray on BT.709 relative luminance, before the HDR display map.
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()": lerp(Y, rgb, s)), before the HDR display map.
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton purity weight of the hue reference's whitening.
   float ColorGradingIntensity;  // 1 = vanilla, 0 = no LUT. Scales the uber post's LUT amount (read by the patched uber, "WrapUberLut" in UberLutPatch.h).
   float Dithering;              // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR).
   float VideoAutoHDREnable;     // 0/1. PumboAutoHDR on the videos (DS<N>_Video*.hlsl).
   float VideoAutoHDRBoost;      // 0..1. Video peak = lerp(1, 250 / 80, boost) x the game paper white (PumboAutoHDR's nits are relative to 80), at most the display peak.
   float GammaRampExponent;      // Not a user control: Dead Space 1/2's brightness slider (their SetGammaRamp, hooked in main.cpp), on the scene canvas. 1 (unused) in Dead Space 3.
};

// Define the game specific cbuffer (instance/pass) data here
struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// The motion vector fill's constants (Luma_DS_MotionVectorFill.hlsl, b0), written by "FillMotionVectors"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's (column vectors)
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float reactive_scale;
   float reactive_threshold;
   float reactive_enabled; // 0/1
   float depth_scale;      // 1 / the projection's z scale A: device depth / A is an infinite projection's with the same near (Dead Space 1 writes 1)
   float2 padding;
};

// The SMAA predication signal's constants (Luma_DS_DepthEdges.hlsl, b0)
struct DepthEdgesConstants
{
   float tolerance;   // Plane deviation counted as a full edge, as a fraction of view depth
   float depth_scale; // 1 / the projection's A (see "MotionVectorFillConstants")
   float near_plane;  // View depth = near / (1 - device depth * depth_scale)
   float padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
static_assert(sizeof(CB::DepthEdgesConstants) == 16);
#endif

#endif // LUMA_GAME_CB_STRUCTS
