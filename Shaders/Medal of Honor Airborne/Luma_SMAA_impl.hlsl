// SMAA for Medal of Honor: Airborne, ported from the BL2/TPS and The Witcher 2 setups (the same dgVoodoo DX9 to DX11
// stack).
// Reference: https://github.com/iryoku/smaa
//
// ULTRA preset with color edge detection. The game has no anti-aliasing at all: none of the dumped pixel shaders does
// luma-weighted edge detection, every render target has a sample count of 1, and there is no in-game AA option. So there
// is no native pass to suppress, unlike The Witcher 2, whose grade has a built-in FXAA to skip.
//
// It runs after the final grade, on the gamma canvas: main.cpp drives it from the post-draw callback of whichever final
// pass ran this frame (UberPostProcessBlend 0xB9548800 with DoF on, FGammaCorrectionPixelShader 0x52B868E0 with DoF off),
// so before the HUD draws onto the same canvas. The canvas is gamma (POST_PROCESS_SPACE_TYPE 0) and holds display mapped
// HDR values (above 1 too). The edge detection works in gamma, the neighborhood blend in linear light
// ("Luma_MOHA_SMAALinearize.hlsl") and re-encodes. There is no HDR tail here, Core's display composition runs later.

// "SMAA_T2X" 1 is Mirror's Edge's SMAA T2x (the "MOHA SMAA T2x ..." passes in main.cpp), on the upscalers' motion vectors. The
// scene jitters by a quarter pixel diagonally in two phases. The blending weights take the phase's area texture
// subsamples, the neighborhood blend stays in linear light with the velocity length in alpha, and the resolve blends it
// with the previous frame reprojected by the motion vectors. The output hook below runs at the resolve.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#include "Includes/Common.hlsl"

// Written every frame by "RunPostFinalGradeSMAA" (main.cpp), see "CB::SmaaMetrics"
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
// The depth extract CS supplies the predication mask and the metrics a scale of 2 (1 only without the mask), so the two
// values below matter:
//  - flat threshold = SCALE * SMAA_THRESHOLD = 2 * 0.05 = 0.1, which rejects texture color noise;
//  - silhouette threshold = SCALE * SMAA_THRESHOLD * (1 - STRENGTH) = 2 * 0.05 * 0.5 = 0.05, the plain ULTRA one:
//    predication only brings geometric edges back to normal sensitivity, never below;
//  - PREDICATION_THRESHOLD 0.5 needs no per scene tuning, as the CS hands SMAA an edge-ness in [0, 1] (the deviation from
//    the local tangent plane), not a depth. Tune the CS tolerance instead.
#define SMAA_PREDICATION_STRENGTH  0.5
#define SMAA_PREDICATION_THRESHOLD 0.5
#define SMAAGather(tex, coord)     tex.Gather(LinearSampler, coord, 0)

// The predication signal is a one-sided edge-ness, and morphological edge suppression replaces the local contrast
// adaptation (both in "SMAA.hlsl" and "SMAA_Passes.hlsl"). main.cpp also sets "SMAA_SMOOTH_U_SHAPES" 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1

// SMAAEdgeDetection: tex0 is the gamma encoded graded canvas, tex1 the predication edge-ness (a null texture reads 0,
// with a scale of 1 for the plain ULTRA threshold).
// SMAANeighborhoodBlending: tex0 is the linear copy and tex1 the blend weights, re-encoded to the canvas' gamma. T2x's
// resolve writes alpha 1 like the final passes, never its velocity length (1x keeps the snapshot's alpha, bit identical).
#if SMAA_T2X
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color = float4(linear_to_gamma(color.rgb, GCT_MIRROR), 1.0);
#else
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position) color.rgb = linear_to_gamma(color.rgb, GCT_MIRROR);
#endif

#include "../Includes/SMAA_Passes.hlsl"
