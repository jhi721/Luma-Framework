// Mass Effect 2 (2010) SMAA ULTRA with colour edge detection, ported from ME1 2007 (the same setup as BL2 and TW2). It
// runs on the graded gamma canvas once a pass finishes it (the material, the material-less display map or the gamma
// pass), before the HUD draws onto it. The predication mask comes from "Luma_ME2_DepthExtract.hlsl".

// "SMAA_T2X" 1 is Mirror's Edge's SMAA T2x (main.cpp's "ME2 SMAA T2x" passes, on the upscalers' motion vectors). The
// scene jitters by a quarter pixel diagonally in two phases. The blending weights take the phase's area texture
// subsamples, the neighborhood blend stays in linear light with the velocity length in alpha, and the resolve blends it
// with the previous frame reprojected by the motion vectors. The output hook below runs at the resolve.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#include "Includes/Common.hlsl"

// Written every SMAA frame by "RunPostMaterialSMAA" (main.cpp), see "CB::SmaaMetrics"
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
// Predication is live (the CS mask, SCALE 2, or 1 when the mask is missing), so both values below matter: flat areas
// get SCALE * SMAA_THRESHOLD = 0.10, which rejects texture noise, and silhouettes that times (1 - STRENGTH) = 0.05, the
// ULTRA base. "SMAA_PREDICATION_THRESHOLD" 0.5 is scale free, so tune the CS instead.
#define SMAA_PREDICATION_STRENGTH  0.5
#define SMAA_PREDICATION_THRESHOLD 0.5
#define SMAAGather(tex, coord)     tex.Gather(LinearSampler, coord, 0)

// SMAAEdgeDetection: tex0 is the gamma encoded graded canvas, tex1 the predication edge-ness in [0,1] (a null texture
// reads 0, with a scale of 1 for the plain ULTRA threshold).
// SMAANeighborhoodBlending: tex0 is the same snapshot, filtered in linear light, tex1 the blend weights. The output is
// encoded back to the canvas' gamma. Its alpha stays the snapshot's: 1x writes it back as read and T2x's resolve writes
// RGB only (main.cpp), so T2x's velocity length never reaches the canvas.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR         1
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color.rgb = linear_to_gamma(color.rgb, GCT_MIRROR);
// The predication signal is a one-sided edge-ness, and morphological edge suppression replaces the local contrast
// adaptation (see "SMAA.hlsl"). main.cpp also sets "SMAA_SMOOTH_U_SHAPES" 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1
#include "../Includes/SMAA_Passes.hlsl"
