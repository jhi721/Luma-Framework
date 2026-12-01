#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
#include "../../../Source/Core/includes/shader_types.h"
#endif

namespace CB
{
// Grade controls, drawn in DrawImGuiSettings (main.cpp), read in Luma_ME1_Tonemap.hlsl unless noted. HDR tonemap path
// only, except Exposure and the bloom fields, which apply on the vanilla SDR path too (bloom only when the uber or the
// standalone DOFAndBloom blend runs).
struct LumaGameSettings
{
   float Exposure;               // exposure multiplier (1 = vanilla). Applied scene-referred, pre-grade.
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()"), inside the HDR display map, after the hue emulation, before the rolloff.
   float HighlightsDesaturation; // 0 = off (default). MacLeod-Boynton purity weight of the hue reference's whitening in the HDR display map.
   float BloomIntensity;         // 1 = default. Scales the Luma pyramid ONLY; the game's own glow shares a buffer with the DoF blur and is never scaled.
   float Contrast;               // 1 = vanilla. Power of BT.709 relative luminance around mid gray, inside the HDR display map, after the hue emulation, before the rolloff.
   float Dithering;              // 0/1 toggle. Animated triangular dither at output to break gradient banding.
   // Appended, never reordered: this struct is a C++/HLSL ABI mirror.
   float LumaBloomEnable;    // 0/1. 1 = the Luma multi-scale HDR pyramid replaces the game's bloom (which the gather replacement then stops writing).
   float BloomThreshold;     // Luma_Bloom_impl.hlsl: the linear max-channel value where bloom starts. 1.0 matches the game's own bright-pass; near 0 makes the whole scene glow.
   float VideoAutoHDREnable; // Video_0x1A82565B: 0/1. 1 = light PumboAutoHDR on the Bink movie pass (HDR only); 0 = flat SDR at paper white.
   float VideoAutoHDRBoost;  // 0..1. Highlight-expansion strength; peak = lerp(sRGB white, 250 nits, boost). 0 = off.
   // Not a user setting: the inverse display gamma the FGammaCorrection pass applies (cb4[11].x, measured 0.625), read
   // back by main.cpp and folded into the uber grade's display-linear decode (VanillaToLinear), because the two live in
   // different passes.
   float DisplayGammaInverse;
   // Not a user setting: the engine's BloomScale (gather cb4[11].x, measured 0.1), read back by main.cpp. The Luma
   // pyramid is energy-preserving, so this is the gain that makes BloomIntensity 1 mean vanilla strength.
   float BloomScaleLive;
   float VignetteIntensity; // BioSceneEffect_0xA640835C: 1 = vanilla, 0 = none. Both SDR and HDR.
};

// Game specific cbuffer (instance/pass) data, uploaded at the gamma-correction draw.
struct LumaGameData
{
   // 1 when UberPostProcessBlend ran this frame (its replacement left linear HDR in the intermediate), 0 when the
   // engine skipped it and the gamma pass reads the ungraded fp16 scene, where it must run the whole HDR block itself.
   float UberRanThisFrame;
};

// The motion vector fill's constants (Luma_ME1_MotionVectorFill.hlsl, b0), written by "FillMotionVectors"
struct MotionVectorFillConstants
{
   row_major float4x4 reprojection; // Current clip space to the previous frame's
   float2 jitter_ndc;               // This frame's projection jitter: in the depth, not in the motion vectors
   float2 depth_from_view;          // The projection's depth row: device depth = x + y / view depth
   float reactive_scale;
   float reactive_threshold;
   float reactive_enabled; // 0/1
   float padding;
};

// SMAA's metrics (Luma_SMAA_impl.hlsl, VS+PS b1), written by "RunPostFinalGradeSMAA"
struct SmaaMetrics
{
   float4 rt_metrics;        // (1/W, 1/H, W, H) at output resolution
   float4 predication;       // x = predication threshold scale: 2 with predication, 1 with a null predication texture (plain ULTRA 0.05)
   float4 subsample_indices; // SMAA T2x's jitter phase "SMAA.hlsl" @SUBSAMPLE_INDICES, 0 when the scene didn't jitter (unread without T2x)
};

// The SMAA predication signal's constants (Luma_ME1_DepthExtract.hlsl, b0)
struct DepthExtractConstants
{
   float tolerance; // Plane deviation counted as a full edge, as a fraction of view depth
   float3 padding;
};
} // namespace CB

#ifdef __cplusplus
static_assert(sizeof(CB::MotionVectorFillConstants) == 96); // The HLSL cbuffers' sizes
static_assert(sizeof(CB::SmaaMetrics) == 48);
static_assert(sizeof(CB::DepthExtractConstants) == 16);
#endif

#endif // LUMA_GAME_CB_STRUCTS
