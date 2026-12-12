// Reference: https://github.com/iryoku/smaa

// SMAA ULTRA with colour edge detection on the inner 4:3 frame, right after the inner clip (RE4 2005's form on the same dgVoodoo stack).
// main.cpp runs it on a snapshot of the clip's output (sqrt encoded S, fp16 with HDR, unclamped above 1) and writes it back into the
// clip's target; the game's FXAA passes become copies meanwhile. Edges are detected on the sqrt canvas, and the neighborhood blend
// filters it in the game's linear S (x²) and re-encodes.
// Predicated by the scene depth's edges ("Luma_REHD_DepthEdges.hlsl"). Without a readable depth main.cpp binds no mask and sets the
// scale to 1, which is plain ULTRA (threshold 0.05).

// "SMAA_T2X" 1 is SMAA T2x (main.cpp's "REHD SMAA T2x" passes, Borderlands 2's form): the scene jitters by a quarter pixel diagonally
// in two phases, the blending weights take the phase's area texture subsamples, the neighborhood blend stays in linear S with the
// velocity length in alpha, and the resolve blends it with the previous frame reprojected by the motion vectors, then re-encodes.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#include "Includes/Common.hlsl"

cbuffer SmaaMetricsCB : register(b1)
{
   CB::SmaaMetrics smaa_metrics;
}

#if SMAA_T2X
#define SMAA_SUBSAMPLE_INDICES smaa_metrics.subsample_indices
#define SMAA_REPROJECTION      1
// Core's motion vector target holds the UV delta from the current to the previous position; SMAA's velocity is the opposite
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg)
#endif

#define SMAA_RT_METRICS smaa_metrics.rt_metrics
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION       1
#define SMAA_PREDICATION_SCALE smaa_metrics.predication.x
// With a mask (scale 2) the flat threshold is SCALE * SMAA_THRESHOLD = 0.10 and the silhouette one flat * (1 - STRENGTH) = 0.05
// (ULTRA's). SMAA_PREDICATION_THRESHOLD 0.5 doesn't depend on the scale.
#define SMAA_PREDICATION_STRENGTH  0.5
#define SMAA_PREDICATION_THRESHOLD 0.5
#define SMAAGather(tex, coord)     tex.Gather(LinearSampler, coord, 0)

// The predication signal is a one-sided edge-ness ("SMAA.hlsl"), and morphological edge suppression ("SMAA_Passes.hlsl") replaces the
// local contrast adaptation. main.cpp also sets "SMAA_SMOOTH_U_SHAPES" 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1

// The game's encoding is a 2.0 power (materials write sqrt, every post pass decodes x²), mirrored for the fp16 canvas
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR         1
#define SMAA_NEIGHBORHOOD_DECODE(rgb)             ((rgb) * abs(rgb))
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color.rgb = sign(color.rgb) * sqrt(abs(color.rgb));

#include "../Includes/SMAA_Passes.hlsl"
