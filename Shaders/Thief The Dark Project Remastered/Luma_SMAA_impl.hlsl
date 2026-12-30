// Reference: https://github.com/iryoku/smaa

// SMAA 1x ULTRA with color edge detection, adapted from the Kung Fu Panda mod. main.cpp ("RunSMAA") runs it in place of the game's
// SMAA neighborhood blend, on the gamma encoded scene canvas (fp16 after the upgrades, flames > 1): edges are detected on the encoded
// frame, while the neighborhood blend decodes it, filters in linear light and encodes it back. The edge detection works the
// predication out from the scene depth (D24S8, standard depth, LESS_EQUAL).

// "SMAA_T2X" 1 is SMAA T2x (main.cpp's "SMAA T2x" passes). The scene jitters by a quarter pixel diagonally in two phases. The blending
// weights take the phase's area texture subsamples, the neighborhood blend stays in linear light with the velocity length in alpha, and
// the resolve blends it with the previous frame reprojected by the motion vectors. The output hook below runs at the resolve.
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
// The jitter phase's "SMAA.hlsl" @SUBSAMPLE_INDICES, 0 when the scene didn't jitter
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

// The predication signal above is a one-sided edge-ness, so we use morphological edge suppression in place of the local contrast
// adaptation (both in "SMAA_Passes.hlsl" and "SMAA.hlsl"). main.cpp also sets "SMAA_SMOOTH_U_SHAPES" 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1

#include "../Includes/Color.hlsl"
#include "../Includes/DepthEdges.hlsl"

// The plane deviation of 1 / (1 - device depth), the view depth over the near plane of an infinite projection. The tolerance is a
// fraction of view depth, so the unknown near plane cancels; the far plane's finite distance only bends it right before the far plane.
#define SMAA_PREDICATION_EDGENESS_SAMPLE(tex, texcoord) DepthPredicationEdgenessGather(tex, PointSampler, texcoord, SMAA_RT_METRICS.xy, false, smaa_metrics.predication.z)

// SMAAEdgeDetection: tex0 = the encoded frame, tex1 = the scene depth (null: reads 0, no edges, scale 1)
// SMAANeighborhoodBlending: tex0 = the same frame, decoded from gamma 2.2 ("SMAA_Passes.hlsl"'s default decode) and filtered in
// linear light, tex1 = blendTex; encoded back to gamma 2.2. The alpha is blended as the color (the game's copy back keeps it).
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR 1
#define SMAA_NEIGHBORHOOD_ENCODE(rgb)     linear_to_gamma(rgb, GCT_MIRROR)
#if SMAA_T2X
// At the resolve: tex3 = the frame before SMAA. The resolve's alpha holds the velocity weight, so the scene's alpha is taken from there.
Texture2D tex3 : register(t3);
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color.a = tex3.Load(int3(position.xy, 0)).a;
#endif

#include "../Includes/SMAA_Passes.hlsl"
