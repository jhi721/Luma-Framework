// SMAA implementation for Yakuza Remastered Collection (copied from Saints Row: The Third). Reference: https://github.com/iryoku/smaa
// ULTRA preset + color edge detection, in place of the game's CMAA2 or FXAA, on the post-ccr canvas (2.2 gamma, fp16,
// 1.0 = UI paper white, >1 possible). Edge detection works in gamma, neighborhood blending decodes the same canvas, filters
// it in linear light and re-encodes.
// Predication uses plane-deviation edge-ness in [0,1], which the edge detection computes from the game's R32 scene depth
// (Y3R standard, sky = 1: ASSAO unpacks it as 0.10001 / (1.0001 - d); Y4R/Y5R reversed, sky = 0: about 0.1 / (d + 0.0001),
// measured); main.cpp passes a null texture and scale 1 (plain ULTRA) without it. No SMAAGather: SMAA point-samples the
// three neighbours.

#include "Includes/Common.hlsl"

#define SMAA_RT_METRICS float4(LumaSettings.SwapchainInvSize, LumaSettings.SwapchainSize)
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION 1
// TW2's validated tuning: flagged silhouettes get plain ULTRA (2 x (1 - 0.5) x 0.05), the rest twice that.
#define SMAA_PREDICATION_SCALE     LumaData.CustomData3 // 2, or 1 (plain ULTRA) without depth
#define SMAA_PREDICATION_THRESHOLD 0.5                  // Midpoint of the [0,1] edge-ness signal
#define SMAA_PREDICATION_STRENGTH  0.5

// Edge detection: tex0 = colorTexGamma (gamma canvas snapshot), tex1 = scene depth (may be null)
// Neighborhood blending: tex0 = the same snapshot (gamma 2.2 decode), tex1 = blendTex. Re-encodes to the canvas' gamma.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR 1
#define SMAA_NEIGHBORHOOD_ENCODE(rgb)     linear_to_gamma(rgb, GCT_MIRROR)
// LumaData.CustomData1 != 0: reversed depth. LumaData.CustomData4: the tolerance, TW2's validated 0.02 (a DEV slider).
#include "../Includes/DepthEdges.hlsl"
#define SMAA_PREDICATION_EDGENESS_SAMPLE(tex, texcoord) DepthPredicationEdgenessGather(tex, PointSampler, texcoord, SMAA_RT_METRICS.xy, LumaData.CustomData1 != 0u, LumaData.CustomData4)
// The predication signal above is a one-sided edge-ness; morphological edge suppression in place of the local contrast
// adaptation (both in SMAA_Passes.hlsl / SMAA.hlsl). main.cpp also sets SMAA_SMOOTH_U_SHAPES 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1
#include "../Includes/SMAA_Passes.hlsl"
