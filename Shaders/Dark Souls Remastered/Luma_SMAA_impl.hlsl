// SMAA implementation for Dark Souls Remastered. Reference: https://github.com/iryoku/smaa
// ULTRA preset with color edge detection on the tonemap's output (the gamma 2.2 canvas, before the UI), in place of the game's FXAA
// or no AA; off in the game's TAA mode (main.cpp "RunPostTonemapAA").
// The input is gamma code and carries display-mapped HDR values, so >1 is possible; edge detection works in gamma,
// neighborhood blending filters the same texture in linear light and re-encodes.
// Predication uses plane-deviation edge-ness in [0,1] of the game's R24 scene depth (non-reversed, sky = 1), which the edge detection
// reads itself (Includes/DepthEdges.hlsl); main.cpp passes a null texture and scale 1 (plain ULTRA) without it.

// "SMAA_T2X" 1 is SMAA T2x (main.cpp's "DSR SMAA T2x" passes): the scene jitters by a quarter pixel diagonally in two phases, the
// blending weights take the phase's area texture subsamples, the neighborhood blend stays in linear light with the velocity length in
// alpha, and the resolve blends it with the previous frame reprojected by Luma's motion vectors (Luma_DSR_MotionVectorFill.hlsl). The
// output hook below runs at the resolve.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#include "Includes/Common.hlsl"

#if SMAA_T2X
#define SMAA_SUBSAMPLE_INDICES float4(float(LumaData.CustomData1).xxx, 0.0) // The jitter phase + 1, 0 for an unjittered frame
#define SMAA_REPROJECTION      1
// The motion vectors hold the UV delta from the current to the previous position. SMAA's velocity is the opposite.
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg)
#endif

#define SMAA_RT_METRICS float4(LumaSettings.SwapchainInvSize, LumaSettings.SwapchainSize)
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION 1
// The Witcher 2's tuning: flagged silhouettes get plain ULTRA (2 x (1 - 0.5) x 0.05), the rest twice that.
#define SMAA_PREDICATION_SCALE     LumaData.CustomData3 // 2, or 1 (plain ULTRA) without depth
#define SMAA_PREDICATION_THRESHOLD 0.5                  // Midpoint of the [0,1] edge-ness signal
#define SMAA_PREDICATION_STRENGTH  0.5

// Edge detection: tex0 = colorTexGamma (the tonemap output's snapshot), tex1 = the scene depth (may be null)
// Neighborhood blending: tex0 = colorTex (the same snapshot, filtered in linear light), tex1 = blendTex. Re-encode to the canvas' gamma
// (with T2x at the resolve); nothing reads the canvas alpha after.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR         1
#define SMAA_NEIGHBORHOOD_ENCODE(rgb)             linear_to_gamma(rgb, GCT_MIRROR)
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color.a = 1.0;
// The predication signal above is a one-sided edge-ness; morphological edge suppression in place of the local contrast
// adaptation (see "SMAA.hlsl"). main.cpp also sets SMAA_SMOOTH_U_SHAPES 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1
// Predication: the edge detection computes the edge-ness from the depth itself, for the pixels with a color difference only
#define SMAA_PREDICATION_EDGENESS_SAMPLE(tex, texcoord) DepthPredicationEdgenessGather(tex, PointSampler, texcoord, SMAA_RT_METRICS.xy, false)
#include "../Includes/DepthEdges.hlsl"
#include "../Includes/SMAA_Passes.hlsl"
