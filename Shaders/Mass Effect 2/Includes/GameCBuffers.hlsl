#ifndef LUMA_GAME_CB_STRUCTS
#define LUMA_GAME_CB_STRUCTS

#ifdef __cplusplus
// This include is needed to allow reading shader types from c++.
#include "../../../Source/Core/includes/shader_types.h"
#endif

// Mirrors c++ name spaces.
namespace CB
{
// Mass Effect 2 (2010) user-facing controls, drawn in DrawImGuiSettings and read across the ME2 shaders. A C++/HLSL
// ABI: append fields, never reorder them. Growing it needs an addon rebuild and redeploy, not just a shader reload.
struct LumaGameSettings
{
   float Exposure;               // scene-referred multiplier applied pre-grade (uber, or gamma pass on a raw scene). 1 = vanilla.
   float Saturation;             // 1 = vanilla. Scale of the RGB residual from BT.709 relative luminance ("Saturation()"), inside the HDR display map, after the hue emulation, before the rolloff.
   float Contrast;               // 1 = vanilla. Power of BT.709 relative luminance around mid gray, inside the HDR display map, after the hue emulation, before the rolloff.
   float HighlightsDesaturation; // 0 = off (default). MacLeod-Boynton purity weight of the hue reference's whitening in the HDR display map.
   float Dithering;              // 0/1. Animated triangular dither where a canvas is finished, to break gradient banding.
   // Native look controls. Both scale only the radial/temporal part of a native effect, never its white point: the
   // vignette's centre value (1.010363, 1.000006, 1.163092) is part of the vanilla grade, not a darkening.
   float VignetteIntensity;  // 1 = vanilla radial darkening, 0 = flat (white point kept).
   float FilmGrainIntensity; // 1 = vanilla grain amplitude, 0 = off. Only the grain material perm reads it.
   // Bink movies bypass the scene passes entirely, so without this they sit flat at paper white while gameplay has
   // highlights.
   float VideoAutoHDREnable; // 0/1. 1 = light PumboAutoHDR on the Bink pass (HDR only); 0 = flat SDR at paper white.
   float VideoAutoHDRBoost;  // 0..1 highlight-expansion strength; peak = lerp(sRGB white, 250 nits, boost). 0 = off.
   // Luma HDR bloom pyramid.
   float BloomIntensity;  // 1 = vanilla strength (see BloomScaleLive). Scales only the Luma pyramid: the game's own
                          // glow shares a buffer with the DoF blur and can only be switched off, never scaled.
   float BloomThreshold;  // the linear scene max channel where bloom starts. 1.0 is exactly where the gather's own
                          // bright-pass sits; near 0 the whole scene glows, which is the failure mode.
   float LumaBloomEnable; // 0/1. 1 = the pyramid replaces the game's bloom, which the gather replacement then
                          // stops writing (the DofBloomGather replacement reads this as a boolean).
   float BloomScaleLive;  // not a user setting: the engine's BloomScale (gather cb4[11].x), read back by main.cpp.
                          // The vanilla glow adds BloomScale x blur(bright pass) and the pyramid is
                          // energy-preserving, so this is the gain that makes BloomIntensity 1 mean vanilla.
};

// Game specific cbuffer (instance/pass) data, uploaded per replaced draw: what already ran this frame, for the passes
// whose input depends on it. "UberRanThisFrame" is read by the gather and the FGammaCorrection replacements,
// "CanvasFinishedThisFrame" by FGammaCorrection alone. Both are 0 at that pass when the engine skipped uber post, and
// t0 is then the raw fp16 scene.
struct LumaGameData
{
   float UberRanThisFrame;        // 1 = the uber replacement ran, leaving display-mapped, encoded light in its target
   float CanvasFinishedThisFrame; // 1 = a canvas is already display-mapped, encoded and pre-scaled; wins over the above
};

// The motion vector fill's constants (Luma_ME2_MotionVectorFill.hlsl, b0), written by "FillMotionVectors"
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

// SMAA's metrics (Luma_SMAA_impl.hlsl, b1), written by "RunPostMaterialSMAA"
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
