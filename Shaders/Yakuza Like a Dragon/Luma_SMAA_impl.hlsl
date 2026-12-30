// Reference: https://github.com/iryoku/smaa

// SMAA ULTRA + color edge detection for Yakuza: Like a Dragon, drawn by Core's "DrawSMAA()" in place of the game's FXAA (0x1B7A922F,
// main.cpp), on the scene before the tonemap (linear BT.709, R11G11B10F). Luma_YLAD_SMAAPrep.hlsl gamma encodes the scene into tex0:
// edges are detected on that gamma copy, the neighborhood blend decodes it and filters in linear light, and writes linear into the
// FXAA's target. The predication mask comes from the same prep pass.

// For "gamma_to_linear" and "CB::SmaaMetrics"
#include "Includes/Common.hlsl"

// Written by "DrawSMAAForFXAA" (main.cpp), see "CB::SmaaMetrics": predication x = scale, y = strength: (2, 0.5) with the depth's edges,
// (1, 0) = plain ULTRA without them (z, w: the prep pass' relative depth tolerance and depth flag); subsample_indices: SMAA T2x's (0 = 1x)
cbuffer SmaaMetricsCB : register(b1)
{
   CB::SmaaMetrics smaa_metrics;
}

// "SMAA_T2X" 1 is SMAA T2x (main.cpp's "YLAD SMAA T2x" passes): the scene jitters by a quarter pixel diagonally in two phases, the
// blending weights take the phase's area texture subsamples, the neighborhood blend stays linear with the velocity length in alpha, and
// "smaa_resolve_ps" blends it with the previous frame reprojected by the decoded motion vectors (Luma_YLAD_MotionVectorDecode.hlsl),
// linear into the FXAA's target.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#if SMAA_T2X
#define SMAA_SUBSAMPLE_INDICES smaa_metrics.subsample_indices
#define SMAA_REPROJECTION      1
// The motion vectors hold the UV delta from the current to the previous position. SMAA's velocity is the opposite.
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg)
#endif

#define SMAA_RT_METRICS smaa_metrics.rt_metrics
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION 1
// TW2's validated tuning: flat = SCALE * SMAA_THRESHOLD = 0.10, silhouette = flat * (1 - STRENGTH) = 0.05 (ULTRA base).
// SMAA_PREDICATION_THRESHOLD 0.5 is the midpoint of the [0,1] edge-ness signal.
#define SMAA_PREDICATION_SCALE     smaa_metrics.predication.x
#define SMAA_PREDICATION_STRENGTH  smaa_metrics.predication.y
#define SMAA_PREDICATION_THRESHOLD 0.5

// The predication signal is a one-sided edge-ness, and morphological edge suppression replaces the local contrast adaptation (in
// "SMAA.hlsl" and "SMAA_Passes.hlsl"). main.cpp also sets "SMAA_SMOOTH_U_SHAPES" 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1

// SMAAEdgeDetection: tex0 = colorTexGamma (the gamma copy), tex1 = predicationTex (edge-ness in [0,1])
// SMAANeighborhoodBlending: tex0 = the same gamma copy, decoded and filtered in linear light, tex1 = blendTex. The output stays
// linear (the scene's encoding), so no SMAA_NEIGHBORHOOD_OUTPUT.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR 1

#include "../Includes/SMAA_Passes.hlsl"
