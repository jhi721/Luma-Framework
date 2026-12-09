// Reference: https://github.com/iryoku/smaa

// SMAA ULTRA, 1x or T2x (below), with color edge detection and depth predication. It runs in the AA slot ("DrawLumaSMAA" in main.cpp),
// in place of the game's SMAA 2.x HIGH or its AA-off pass-through, on the gamma 2.2 encoded frame (the post pass' output, with values
// above 1 kept by the fp16 mirror). Edges are detected on the encoded frame, while the neighborhood blend decodes it, filters in linear
// light and encodes it back. The predication mask comes from "Luma_TFTB_DepthEdges.hlsl".
// Adapted from the Kung Fu Panda mod's version.

// "SMAA_T2X" 1 is SMAA T2x (main.cpp's "TFTB SMAA T2x" passes): the scene jitters by a quarter pixel diagonally in two phases, the
// blending weights take the phase's area texture subsamples, the neighborhood blend stays in linear light with the velocity length in
// alpha, and the resolve blends it with the previous frame reprojected by Luma's motion vectors, then encodes it through
// "SMAA_NEIGHBORHOOD_OUTPUT".
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#include "Includes/GameCBuffers.hlsl"

cbuffer SmaaMetricsCB : register(b1)
{
   CB::SmaaMetrics smaa_metrics;
}

#if SMAA_T2X
#define SMAA_SUBSAMPLE_INDICES smaa_metrics.subsample_indices
#define SMAA_REPROJECTION      1
// The motion vector target holds the UV delta from the current to the previous position. SMAA's velocity is the opposite.
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg)
#endif

#define SMAA_RT_METRICS smaa_metrics.rt_metrics
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION       1
#define SMAA_PREDICATION_SCALE smaa_metrics.predication.x
// With the mask (scale 2), the flat threshold is SCALE * SMAA_THRESHOLD = 0.10 and the silhouette one is flat * (1 - STRENGTH) = 0.05,
// the ULTRA base. "SMAA_PREDICATION_THRESHOLD" 0.5 is scale-free, so tune the mask itself.
#define SMAA_PREDICATION_STRENGTH  0.5
#define SMAA_PREDICATION_THRESHOLD 0.5
#define SMAAGather(tex, coord)     tex.Gather(LinearSampler, coord, 0)

// The predication signal is a one-sided edge-ness, so morphological edge suppression replaces the local contrast adaptation (see
// "SMAA_Passes.hlsl" and "SMAA.hlsl"). main.cpp also sets "SMAA_SMOOTH_U_SHAPES" to 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1

#include "../Includes/Color.hlsl"

// "SMAAEdgeDetection" reads the encoded frame (tex0) and the predication edge-ness in [0, 1] (tex1, which reads 0 when null, with scale 1).
// "SMAANeighborhoodBlending" reads the same frame (tex0) and "blendTex" (tex1), decodes the frame from gamma 2.2, filters it in linear
// light and encodes it back. The alpha (the post pass' luma) is blended like the color.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR         1
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color.rgb = linear_to_gamma(color.rgb, GCT_MIRROR);

#include "../Includes/SMAA_Passes.hlsl"
