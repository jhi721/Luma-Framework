// Mass Effect (2007) Bink movie pass (Y'CbCr to R'G'B'), drawn straight onto the canvas, never through the scene passes.
// We restore the vanilla clamp, then apply a light PumboAutoHDR.

// clang-format off
#include "Includes/Common.hlsl"       // game-local: pulls GameCBuffers (LumaGameSettings VideoAutoHDR* fields) + shared Common
#include "Includes/GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask
// clang-format on

// Light AutoHDR on movies, with a low peak: Bink is low bitrate, and a higher peak amplifies its block artifacts.
// "PumboAutoHDR" is a no-op in SDR (the display peak is the paper white), so no display branch is needed.
#ifndef ENABLE_VIDEO_AUTO_HDR
#define ENABLE_VIDEO_AUTO_HDR 1
#endif

// Y' and the two chroma planes (which is Cb and which Cr depends on the cb4 matrix).
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t2 : register(t2);

SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);

// Named per pass (see "GameBindings.hlsl"): the same cb4 rows are DoF and grade parameters in the post chain.
#define BinkRowR     PsConstants[8]
#define BinkRowG     PsConstants[9]
#define BinkRowB     PsConstants[10]
#define BinkConstant PsConstants[11] // .x = the constant input the matrix's fourth column multiplies, .w = output alpha

// All 13 interpolators declared in order, as linkage is by register (see "Luma_ME1_Tonemap.hlsl"). Only TEXCOORD0
// (v5.xy, the movie UV) is read.
void main(DGV_MAIN_SIGNATURE)
{
   // The plane fetches and their dgVoodoo masks, verbatim (all three planes share v5.xy).
   float4 yuv1;
   yuv1.x = ApplyDgvMask(t0.Sample(s0_s, v5.xy), DgvMaskT0, DgvFillT0).x;
   yuv1.y = ApplyDgvMask(t1.Sample(s1_s, v5.xy), DgvMaskT1, DgvFillT1).x;
   yuv1.z = ApplyDgvMask(t2.Sample(s2_s, v5.xy), DgvMaskT2, DgvFillT2).x;
   yuv1.w = BinkConstant.x;

   // Y'CbCr to R'G'B' with the constants' matrix (the verbatim dp4 rows).
   float3 rgb;
   rgb.r = dot(BinkRowR, yuv1);
   rgb.g = dot(BinkRowG, yuv1);
   rgb.b = dot(BinkRowB, yuv1);

   // The vanilla clamp, which vanilla got for free from the 8 bit UNORM canvas: our fp16 canvas clips nothing.
   rgb = saturate(rgb);

   float3 lin = gamma_to_linear(rgb);
#if ENABLE_VIDEO_AUTO_HDR
   lin = VideoAutoHDR(lin, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
#endif

   // The same pre-scale as the scene passes, so movies land at gameplay brightness. The canvas is gamma encoded, and the
   // composition decodes it at present.
   o0.rgb = linear_to_gamma(lin * GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true));
   o0.w = BinkConstant.w; // vanilla alpha (constant)
}
