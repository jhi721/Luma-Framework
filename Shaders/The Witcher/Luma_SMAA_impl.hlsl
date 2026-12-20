// Reference: https://github.com/iryoku/smaa

// SMAA ULTRA with color edge detection, ported from Mass Effect 2007 (BL2/TPS and Witcher 2 lineage, the same dgVoodoo stack).
// The game ships no antialiasing. Injected at the scene's end (its first post pass, see "EndScene" in main.cpp), before the post
// effects and the UI. Edges are detected on the gamma canvas, and the neighborhood blend filters it in linear light (below) and
// encodes it back. The predication mask comes from "Luma_Witcher_DepthEdges.hlsl".

// "SMAA_T2X" 1 is Mirror's Edge's SMAA T2x (main.cpp's "Witcher SMAA T2x" passes, on the upscalers' motion vectors). The scene
// jitters by a quarter pixel diagonally in two phases. The blending weights take the phase's area texture subsamples, the
// neighborhood blend stays in linear light with the velocity length in alpha, and the resolve blends it with the previous frame
// reprojected by the motion vectors. The output hook below runs at the resolve.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#include "Includes/Common.hlsl"

// Written by "DrawSMAAOnScene" (main.cpp)
cbuffer SmaaMetricsCB : register(b1)
{
   CB::SmaaMetrics smaa_metrics;
}

#if SMAA_T2X
#define SMAA_SUBSAMPLE_INDICES smaa_metrics.subsample_indices
#define SMAA_REPROJECTION      1
// The motion vector target ("gd.mv.texture" in main.cpp) holds the UV delta from the current to the previous position. SMAA's velocity
// is the opposite.
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg)
#endif

#define SMAA_RT_METRICS smaa_metrics.rt_metrics
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION       1
#define SMAA_PREDICATION_SCALE smaa_metrics.predication.x
// Predication is live (the CS mask, SCALE 2), so both values below matter: flat areas get SCALE * SMAA_THRESHOLD = 0.10,
// silhouettes that times (1 - STRENGTH) = 0.05, the ULTRA base. "SMAA_PREDICATION_THRESHOLD" 0.5 is scale free, so tune
// the CS instead.
#define SMAA_PREDICATION_STRENGTH  0.5
#define SMAA_PREDICATION_THRESHOLD 0.5
#define SMAAGather(tex, coord)     tex.Gather(LinearSampler, coord, 0)

// SMAAEdgeDetection: tex0 is the gamma encoded canvas, tex1 the predication edge-ness in [0,1] (a null texture reads 0, with a
// scale of 1 for the plain ULTRA threshold).
// SMAANeighborhoodBlending: tex0 is the same snapshot, filtered in linear light, tex1 the blend weights.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR 1
// The output is encoded back to the canvas' gamma. With T2x that happens at the resolve, which main.cpp draws without writing
// alpha, so the scene keeps its own.
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color.rgb = linear_to_gamma(color.rgb, GCT_MIRROR);
// The predication signal is a one-sided edge-ness, and morphological edge suppression replaces the local contrast adaptation
// (see "SMAA.hlsl"). main.cpp also sets "SMAA_SMOOTH_U_SHAPES" 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1
#include "../Includes/SMAA_Passes.hlsl"
