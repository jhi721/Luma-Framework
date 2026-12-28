#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

namespace CB {
// User controls, registered in Main.cpp
struct LumaGameSettings
{
   float Dithering; // 0/1. Animated triangular dither at output, to break gradient banding.
   float VideoAutoHDREnable; // Video_0x72C37F0F: 0/1. 1 = light PumboAutoHDR on the Bink movie pass (HDR only).
   float VideoAutoHDRBoost; // 0..1. Highlight-expansion strength; peak = lerp(sRGB white, 250 nits, boost). 0 = off.
   // Read by the display map ("Includes/DisplayMap.hlsl")
   float Exposure; // 1 = vanilla. Multiplier on the frame in linear, before the display map.
   float Contrast; // 1 = vanilla. Power around mid gray on BT.709 relative luminance, before the HDR display map.
   float Saturation; // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()": lerp(Y, rgb, s)), before the HDR display map.
   float GammaRampExponent; // 1 = identity. The game's gamma slider (its GDI ramp, swallowed in Main.cpp), on the gamma encoded frame. Not a setting.
   // Luma Bloom, read by the glow composite ("Glow_0x54F4B86D_0xCFC5BB0A.ps_5_0.hlsl")
   float LumaBloomEnable; // 0/1. 1 = Core's bloom pyramid replaces the game's glow.
   float BloomIntensity; // 1 = vanilla strength, multiplies the area's glow intensity
   float HDRTonemap; // 0/1. 0 = the vanilla clipped frame, on HDR displays too.
};

struct LumaGameData
{
   float DisplayMapped; // The display map already ran where the GUI started, so "FinishCanvas" only keeps the frame in range
   float HasWorld; // The frame drew the world. Without it, it's only UI (menus, loading screens) or a video, see "FinishCanvas".
};

// The motion vector fill's constants (Luma_Witcher_MotionVectorFill.cs_5_0.hlsl, b0), written by "FillMotionVectors"
struct MotionVectorFillConstants
{
   float4 reprojection[4]; // Current clip space to the previous frame's, by rows (column vectors)
   float2 jitter_ndc; // This frame's projection jitter: in the depth, not in the motion vectors
   float reactive_scale; // The additive draws' reactivity, scaled
   float reactive_threshold; // The alpha blended draws': under it 0, over it 0.9
   float reactive_enabled; // 0/1: the fill also writes the reactive and transparency & composition masks
   float3 padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96); // The HLSL cbuffer's size
#endif

#endif // LUMA_GAME_CB_STRUCTS
