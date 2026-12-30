// SMAA Ultra replacement for the trilogy-wide MiniEngine FXAA chain.
// Reference: https://github.com/iryoku/smaa
// Color-edge detection reads the gamma-encoded post snapshot; neighborhood blending filters the same snapshot in linear
// light and re-encodes, so stage 2 still decodes a gamma result.

#include "../Includes/Common.hlsl"

// Filled by the FXAA replacement hook in main.cpp.
cbuffer SmaaMetricsCB : register(b1)
{
   float4 SmaaRtMetrics;
   // x = off-edge threshold scale: 2 with the predication depth, 1 for plain Ultra without it. yzw unused.
   float4 SmaaPredication;
}

#define SMAA_RT_METRICS SmaaRtMetrics
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION 1
// Flat areas get SCALE * SMAA_THRESHOLD = 0.10, silhouettes that times (1 - STRENGTH) = 0.05, the ULTRA base.
#define SMAA_PREDICATION_SCALE     SmaaPredication.x
#define SMAA_PREDICATION_STRENGTH  0.5
#define SMAA_PREDICATION_THRESHOLD 0.5 // Midpoint of the [0,1] edge-ness signal
#define SMAAGather(tex, coord)     tex.Gather(LinearSampler, coord, 0)

// SMAAEdgeDetection
// tex0 = gamma post color; tex1 = the game's R24 scene depth for the predication (non-reversed, sky = 1), or null.

// SMAANeighborhoodBlending
// tex0 = the same gamma post color, filtered in linear light; tex1 = blend weights. Re-encode to the buffer's gamma.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR 1
#define SMAA_NEIGHBORHOOD_ENCODE(rgb)     linear_to_gamma(rgb, GCT_MIRROR)
// The predication signal is a one-sided edge-ness, and morphological edge suppression replaces the local contrast
// adaptation (see "SMAA.hlsl"). main.cpp also sets "SMAA_SMOOTH_U_SHAPES" 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1

// The predication reads the scene depth itself: only pixels with a color difference ask for it
#define SMAA_PREDICATION_EDGENESS_SAMPLE(tex, texcoord) DepthPredicationEdgenessGather(tex, PointSampler, texcoord, SMAA_RT_METRICS.xy, false)
#include "../Includes/DepthEdges.hlsl"
#include "../Includes/SMAA_Passes.hlsl"
