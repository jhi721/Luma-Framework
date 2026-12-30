// SMAA implementation for Chrome Engine (Dead Island DE, Riptide DE, Dying Light). Reference: https://github.com/iryoku/smaa
// ULTRA preset on the tonemap's output (main.cpp "RunPostTonemapAA"), in place of the game's SMAA T2x passes, before its motion blur,
// postprocess and UI. That target holds linear values (Luma upgrades it to R16G16B16A16_FLOAT and drops its sRGB views), HDR above 1:
// edge detection reads a gamma 2.2 snapshot of it ("CE SMAA Gamma Snapshot PS", Luma_CE_SMAA.hlsl), neighborhood blending filters the
// same snapshot in linear light and writes linear values back.
// Predication uses the plane-deviation edge-ness in [0,1] of the game's reversed Z scene depth (ZBUFFER, D32_FLOAT_S8X24, read as
// R32_FLOAT_X8X24, the camera motion pass' t0); main.cpp passes a null texture and scale 1 (plain ULTRA) without it.

// "SMAA_T2X" 1 is SMAA T2x (main.cpp's "CE SMAA T2x" passes): the scene jitters by a quarter pixel diagonally in two phases (the
// engine's jitter table), the blending weights take the phase's area texture subsamples, the neighborhood blend keeps the velocity
// length in alpha, and the resolve blends it with the previous frame reprojected by the game's motion vectors (1_RG16F_MV: UV, current
// minus previous, SMAA's own convention). The output hook below then runs at the resolve.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#include "Includes/Common.hlsl"

#if SMAA_T2X
#define SMAA_SUBSAMPLE_INDICES float4(float(LumaData.CustomData1).xxx, 0.0) // The jitter phase + 1, 0 for an unjittered frame
#define SMAA_REPROJECTION      1
#endif

#define SMAA_RT_METRICS float4(LumaSettings.SwapchainInvSize, LumaSettings.SwapchainSize)
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION 1
// The Witcher 2's tuning: flagged silhouettes get plain ULTRA (2 x (1 - 0.5) x 0.05), the rest twice that.
#define SMAA_PREDICATION_SCALE     LumaData.CustomData3 // 2, or 1 (plain ULTRA) without depth
#define SMAA_PREDICATION_THRESHOLD 0.5                  // Midpoint of the [0,1] edge-ness signal
#define SMAA_PREDICATION_STRENGTH  0.5

// Edge detection: tex0 = colorTexGamma (the gamma snapshot), tex1 = the scene depth (may be null)
// Neighborhood blending: tex0 = colorTex (the same snapshot, filtered in linear light), tex1 = blendTex. Written linear; the tonemap
// wrote alpha 1 (nothing after reads it).
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR         1
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color.a = 1.0;
// The predication signal above is a one-sided edge-ness; morphological edge suppression in place of the local contrast
// adaptation (see "SMAA.hlsl"). main.cpp also sets SMAA_SMOOTH_U_SHAPES 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1
// The predication reads the scene depth itself: only pixels with a color difference ask for it
#define SMAA_PREDICATION_EDGENESS_SAMPLE(tex, texcoord) DepthPredicationEdgenessGather(tex, PointSampler, texcoord, SMAA_RT_METRICS.xy, true)
#include "../Includes/DepthEdges.hlsl"
#include "../Includes/SMAA_Passes.hlsl"
