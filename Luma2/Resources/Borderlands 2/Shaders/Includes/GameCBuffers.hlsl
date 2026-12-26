#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

namespace CB {
// User controls, registered in Main.cpp. Exposure, BloomIntensity, VignetteIntensity and Dithering act in SDR too, the other grade fields in HDR only.
struct LumaGameSettings
{
   float HDRTonemap; // 0/1. 0 = the vanilla clamped grade, on HDR displays too.
   float Exposure; // 1 = vanilla. Multiplier on the scene, before the grade.
   float Contrast; // 1 = vanilla. Power of BT.709 relative luminance around mid gray (see "GammaCanvasDisplayMap").
   float Saturation; // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance (see "GammaCanvasDisplayMap").
   float HighlightsDesaturation; // 0 = off. MacLeod-Boynton purity weight of the whitening reference (see "GammaCanvasDisplayMap").
   float BloomIntensity; // 1 = the vanilla energy, 0 = none. Luma's bloom only.
   float VignetteIntensity; // 1 = vanilla, 0 = none.
   float Dithering; // 0/1. Output dither against banding (8 bit SDR, 10 bit PQ HDR).
   float VideoAutoHDREnable; // 0/1. PumboAutoHDR on the Bink passes (Video*.ps_5_0.hlsl).
   float VideoAutoHDRBoost; // 0..1. Video peak = lerp(SDR white, 250 nits, boost).
};

struct LumaGameData
{
   float Dummy; // hlsl doesn't support empty structs
};

// Of the motion vector fill (Luma_BL2_MotionVectorFill.hlsl, b0)
struct MotionVectorFillConstants
{
   float4 reprojection[4]; // This frame's clip space to the previous one's, by rows (column vectors)
   float2 jitter_ndc; // This frame's jitter, y up: in the depth, not in the motion vectors
   float2 depth_from_view; // Device depth = x + y / view depth
   float reactive_scale;
   float reactive_threshold;
   float2 padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96); // The HLSL cbuffer's size
#endif

#endif // LUMA_GAME_CB_STRUCTS
