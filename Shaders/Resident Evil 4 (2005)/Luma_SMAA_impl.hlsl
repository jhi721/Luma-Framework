// Reference: https://github.com/iryoku/smaa

// SMAA ULTRA with colour edge detection, MGR:R's 1x form on the same dgVoodoo stack, on top of the game's MSAA or alone with it off.
// main.cpp runs it on a snapshot of the frame right after the bloom add (gamma encoded, 1 = paper white, before the HUD) and writes it
// back into the bloom add's target. Edges are detected on the gamma snapshot, and the neighborhood blend filters it in linear light and
// re-encodes.
// Predicated by the scene depth's edges ("Luma_RE4_DepthEdges.hlsl"). Without a readable depth main.cpp binds no mask and sets the
// scale to 1, which is plain ULTRA (threshold 0.05).

#include "Includes/Common.hlsl"

cbuffer SmaaMetricsCB : register(b1)
{
   CB::SmaaMetrics smaa_metrics;
}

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

// "SMAAEdgeDetection": tex0 = the gamma snapshot, tex1 = the predication edge-ness in [0,1] (a null texture reads 0, with scale 1).
// "SMAANeighborhoodBlending": tex0 = the same snapshot, tex1 = blendTex, re-encoded to the target's gamma.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR         1
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color.rgb = linear_to_gamma(color.rgb, GCT_MIRROR);

#include "../Includes/SMAA_Passes.hlsl"
