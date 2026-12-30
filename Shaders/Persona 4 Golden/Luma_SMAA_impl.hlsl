// Reference: https://github.com/iryoku/smaa

// SMAA 1x ULTRA with color edge detection and depth predication, as in Thief Remastered. main.cpp ("RunSMAA") runs it on the finished
// scene, before the game's motion blur draws or, without them, before Final, which then skips its FXAA.
// The scene is a gamma encoded canvas (fp16 after the upgrades, with additive draws above 1). Edges are detected on the encoded frame,
// while the neighborhood blend decodes it, filters in linear light and encodes it back. The edge detection works the predication out from
// the scene depth (D24S8, not reversed), which main.cpp copies into an R24G8 texture.

// Set "SMAA_T2X" to 1 for SMAA T2x (the "SMAA T2x" passes in main.cpp). The scene jitters by a quarter pixel diagonally in two phases. The
// blending weights take the area texture subsamples of the phase, the neighborhood blend stays in linear light with the velocity length in
// alpha, and the resolve blends it with the previous frame, reprojected by the motion vectors. The output hook below then runs in the
// resolve.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#include "Includes/GameCBuffers.hlsl"

cbuffer SmaaMetricsCB : register(b1)
{
   CB::SmaaMetrics smaa_metrics;
}

#define SMAA_RT_METRICS smaa_metrics.rt_metrics
#if SMAA_T2X
// "SMAA.hlsl"'s @SUBSAMPLE_INDICES for the jitter phase, 0 when the scene didn't jitter
#define SMAA_SUBSAMPLE_INDICES float4(smaa_metrics.predication.yyy, 0)
#define SMAA_REPROJECTION      1
// The motion vector target holds the UV delta from the current to the previous position. SMAA's velocity is the opposite.
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg)
#endif
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION       1
#define SMAA_PREDICATION_SCALE smaa_metrics.predication.x
// Predication is live (the depth's edges, scale 2.0), so both values below matter: flat = SCALE * SMAA_THRESHOLD = 0.10 and
// silhouette = flat * (1 - STRENGTH) = 0.05 (the ULTRA base). "SMAA_PREDICATION_THRESHOLD" 0.5 is scale-free, so tune the tolerance.
#define SMAA_PREDICATION_STRENGTH  0.5
#define SMAA_PREDICATION_THRESHOLD 0.5
#define SMAAGather(tex, coord)     tex.Gather(LinearSampler, coord, 0)

// The predication is a one-sided edge-ness, so we use morphological edge suppression in place of the local contrast adaptation
// (see "SMAA_Passes.hlsl" and "SMAA.hlsl"). main.cpp also sets "SMAA_SMOOTH_U_SHAPES" to 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1

#include "../Includes/Color.hlsl"
#include "../Includes/DepthEdges.hlsl"

// The plane deviation of 1 / (1 - device depth). That is proportional to view depth, and the tolerance is a fraction of view depth, so we
// need no camera constants.
#define SMAA_PREDICATION_EDGENESS_SAMPLE(tex, texcoord) DepthPredicationEdgenessGather(tex, PointSampler, texcoord, SMAA_RT_METRICS.xy, false, smaa_metrics.predication.z)

// SMAAEdgeDetection: tex0 is the encoded frame, tex1 is the scene depth (null reads 0, which has no edges, with a scale of 1).
// SMAANeighborhoodBlending: tex0 is the same frame, decoded from gamma 2.2 (the default decode of "SMAA_Passes.hlsl") and filtered in
// linear light, tex1 is blendTex. The output is encoded back to gamma 2.2. The alpha is blended as the color (Final doesn't read it with
// SMAA).
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR 1
#define SMAA_NEIGHBORHOOD_ENCODE(rgb)     linear_to_gamma(rgb, GCT_MIRROR)

#include "../Includes/SMAA_Passes.hlsl"
