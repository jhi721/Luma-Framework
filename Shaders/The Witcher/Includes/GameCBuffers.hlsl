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
// Define the game specific cbuffer settings here. They don't need 4 bytes alignment.
struct LumaGameSettings
{
   float Dithering;          // 0/1. Animated triangular dither at output (Present_0x880A17D3) to break gradient banding.
   float VideoAutoHDREnable; // Video_0x72C37F0F: 0/1. 1 = light PumboAutoHDR on the Bink movie pass (HDR only).
   float VideoAutoHDRBoost;  // 0..1. Highlight-expansion strength; peak = lerp(sRGB white, 250 nits, boost). 0 = off.
   // Read by the display map ("Includes/DisplayMap.hlsl")
   float Exposure;               // 1 = vanilla. Multiplier on the frame in linear, before the display map.
   float Contrast;               // 1 = vanilla. Power around mid gray on BT.709 relative luminance, before the HDR display map.
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()": lerp(Y, rgb, s)), before the HDR display map.
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton purity weight of the hue reference's whitening.
   float GammaRampExponent;      // 1 = identity. The game's gamma slider (its GDI ramp, swallowed in main.cpp), on the gamma encoded frame.
   // Luma Bloom, read by the glow composite ("Glow_0x54F4B86D_0xCFC5BB0A.ps_5_0.hlsl")
   float LumaBloomEnable; // 0/1, mirrors main.cpp "g_luma_bloom_enable": 1 = Core's bloom pyramid replaces the game's glow
   float BloomIntensity;  // 1 = vanilla strength, multiplies the area's glow intensity
};

// Define the game specific cbuffer (instance/pass) data here
struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// The motion vector fill's constants (Luma_Witcher_MotionVectorFill.hlsl, b0), written by main.cpp's "FillMotionVectors"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's (column vectors)
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float reactive_scale;            // The additive draws' reactivity, scaled
   float reactive_threshold;        // The alpha blended draws': under it 0, over it 0.9
   float reactive_enabled;          // 0/1: the fill also writes the reactive and transparency & composition masks
   float3 padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96);
#endif

#endif // LUMA_GAME_CB_STRUCTS
