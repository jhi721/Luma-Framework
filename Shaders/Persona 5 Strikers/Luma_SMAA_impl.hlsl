// SMAA implementation for Persona 5 Strikers. Reference: https://github.com/iryoku/smaa
// ULTRA preset + color edge detection on the composite's canvas (swapchain, upscaled canvas, or its render resolution target, which
// the game then stretches) before the UI, replacing the game's FXAA (which runs after the UI). main.cpp passes the
// canvas size in LumaData.CustomData1/2.
// The canvas is linear (1 = UI paper white, HDR above), so edge detection reads a gamma copy (Luma_P5S_SMAAEncode); neighborhood
// blending filters that copy in linear light (no linear copy of the canvas) and re-encodes to gamma for Luma_P5S_SMAAFinalize (RCAS),
// or writes the canvas.
// Predication reads the game's full resolution D32 scene depth (the copy the SSAO downsample reads; reversed Z, sky = 0); without it
// main.cpp passes null and scale 1 (plain ULTRA).
// No SMAAGather: SMAA point-samples the center and its left and top neighbours.

#include "Includes/Common.hlsl"

// "SMAA_T2X" 1 is SMAA T2x (main.cpp's "P5S SMAA T2x" passes). The scene jitters by a quarter pixel diagonally in two phases. The
// blending weights take the phase's area texture subsamples, the neighborhood blend stays in linear light with the velocity length in
// alpha, and the resolve blends it with the previous frame reprojected by the motion vectors. The output hook below runs at the resolve.
#ifndef SMAA_T2X
#define SMAA_T2X 0
#endif

#define SMAA_CANVAS_SIZE float2(LumaData.CustomData1, LumaData.CustomData2)
#define SMAA_RT_METRICS  float4(1.0 / SMAA_CANVAS_SIZE, SMAA_CANVAS_SIZE)
#if SMAA_T2X
// The jitter phase's "SMAA.hlsl" @SUBSAMPLE_INDICES (main.cpp's CustomData4), 0 when the scene didn't jitter
#define SMAA_SUBSAMPLE_INDICES float4(LumaData.CustomData4.xxx, 0)
#define SMAA_REPROJECTION      1
// The motion vector target ("mv_texture" in main.cpp) holds the UV delta from the current to the previous position. SMAA's velocity is
// the opposite.
#define SMAA_DECODE_VELOCITY(sample) (-(sample).rg)
#endif
#define SMAA_PRESET_ULTRA
#define SMAA_PREDICATION 1
// TW2's validated tuning: flagged silhouettes get plain ULTRA (2 x (1 - 0.5) x 0.05), the rest twice that.
#define SMAA_PREDICATION_SCALE     LumaData.CustomData3 // 2, or 1 (plain ULTRA) without depth
#define SMAA_PREDICATION_THRESHOLD 0.5                  // Midpoint of the [0,1] edge-ness signal
#define SMAA_PREDICATION_STRENGTH  0.5

// Edge detection: tex0 = colorTexGamma (gamma copy of the canvas), tex1 = the scene depth (may be null)
// Neighborhood blending: tex0 = colorTex (the same gamma copy, decoded per texel), tex1 = blendTex. With RCAS, gamma encoded for the
// finalize pass; without, this writes the canvas, so it applies the finalize pass's dither. Under T2x the neighborhood blend writes the
// jitter phase's linear frame and this hook runs at the resolve instead, with alpha 1 as the composite wrote it, never the velocity length.
#define SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR 1
#define SMAA_NEIGHBORHOOD_OUTPUT(color, position)              \
   color.a = (SMAA_T2X ? 1.0 : color.a);                       \
   [branch] if (LumaSettings.GameSettings.RCASSharpness > 0.0) \
       color.rgb = linear_to_gamma(color.rgb, GCT_MIRROR);     \
   else P5S_DitherOutput(color.rgb, position.xy / SMAA_CANVAS_SIZE);
// The predication signal above is a one-sided edge-ness; morphological edge suppression in place of the local contrast
// adaptation (both in SMAA_Passes.hlsl / SMAA.hlsl). main.cpp also sets SMAA_SMOOTH_U_SHAPES 0.
#define SMAA_PREDICATION_EDGENESS           1
#define SMAA_MORPHOLOGICAL_EDGE_SUPPRESSION 1
// The predication reads the scene depth itself: only pixels with a color difference ask for it
#define SMAA_PREDICATION_EDGENESS_SAMPLE(tex, texcoord) DepthPredicationEdgenessGather(tex, PointSampler, texcoord, SMAA_RT_METRICS.xy, true)
#include "../Includes/DepthEdges.hlsl"
#include "../Includes/SMAA_Passes.hlsl"
