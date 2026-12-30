// SMAA implementation for Saints Row: The Third Remastered, ported from Saints Row: The Third. Reference: https://github.com/iryoku/smaa
// ULTRA preset with color edge detection, in place of the game's FXAA (pbr_fxaa 0xD928AE8D): it reads the tonemap output and
// writes FXAA's render target, before compose adds grain and the GUI (RCAS Sharpness then runs in compose).
// The input is gamma code and carries display-mapped HDR values, so >1 is possible; edge detection works in gamma,
// neighborhood blending filters the same texture in linear light and re-encodes.
// Predication uses plane-deviation edge-ness in [0,1] of the game's R24 scene depth (non-reversed, sky = 1), which the edge detection
// reads itself (Includes/DepthEdges.hlsl); main.cpp passes a null texture and scale 1 (plain ULTRA) without it.

#include "Includes/Common.hlsl"

// "SMAA_T2X" 1 is SMAA T2x (main.cpp's "SRTTR SMAA T2x" passes), in place of the game's TAA with in-game Anti-Aliasing = TAA: the
// HDR scene before the bloom, encoded to gamma code by Luma_SRTTR_SMAAT2xScene.hlsl, which the game's 2x jitter moves by a quarter
// pixel diagonally in two phases. The blending weights take the phase's area texture subsamples, the neighborhood blend stays in
// linear light with the velocity length in alpha, and the resolve blends it with the previous frame reprojected by the motion
// vectors. The output hook below runs at the resolve.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#define SMAA_RT_METRICS float4(LumaSettings.SwapchainInvSize, LumaSettings.SwapchainSize)
#if SMAA_T2X
// The jitter phase's "SMAA.hlsl" @SUBSAMPLE_INDICES (main.cpp's CustomData4), 0 when the scene didn't jitter
#define SMAA_SUBSAMPLE_INDICES float4(LumaData.CustomData4.xxx, 0)
#define SMAA_REPROJECTION      1
// The SR inputs' motion vectors (Luma_SRTTR_SRInputs.hlsl) are previous - current in pixels; SMAA's velocity is current - previous in UV
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg * LumaSettings.SwapchainInvSize)
#endif
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION 1
// TW2's validated tuning: flagged silhouettes get plain ULTRA (2 x (1 - 0.5) x 0.05), the rest twice that.
#define SMAA_PREDICATION_SCALE     LumaData.CustomData3 // 2, or 1 (plain ULTRA) without depth
#define SMAA_PREDICATION_THRESHOLD 0.5                  // Midpoint of the [0,1] edge-ness signal
#define SMAA_PREDICATION_STRENGTH  0.5

// Edge detection: tex0 = colorTexGamma (FXAA's input, or T2x's encoded scene), tex1 = the scene depth (may be null)
// Neighborhood blending: tex0 = colorTex (the same input, filtered in linear light), tex1 = blendTex. Re-encode to the canvas' gamma.
// With T2x the resolve re-encodes instead (Luma_SRTTR_SMAAT2xScene.hlsl decodes its RGB), so the velocity length stays in alpha.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR 1
#define SMAA_NEIGHBORHOOD_ENCODE(rgb)     linear_to_gamma(rgb, GCT_MIRROR)
// The predication signal above is a one-sided edge-ness; morphological edge suppression in place of the local contrast
// adaptation (both in "SMAA_Passes.hlsl" and "SMAA.hlsl"). main.cpp also sets SMAA_SMOOTH_U_SHAPES 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1
// Predication: the edge detection computes the edge-ness from the depth itself, for the pixels with a color difference only
#define SMAA_PREDICATION_EDGENESS_SAMPLE(tex, texcoord) DepthPredicationEdgenessGather(tex, PointSampler, texcoord, SMAA_RT_METRICS.xy, false)
#include "../Includes/DepthEdges.hlsl"
#include "../Includes/SMAA_Passes.hlsl"
