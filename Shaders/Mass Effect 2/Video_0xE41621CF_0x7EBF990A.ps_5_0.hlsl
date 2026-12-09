// Mass Effect 2 (2010) Bink movie pass (Y'CbCr to R'G'B'), drawn straight onto the canvas, never through the scene
// passes. We restore the vanilla clamp, then apply a light PumboAutoHDR, without which a cutscene sits flat at paper
// white. The body is from the 0xE41621CF disassembly.

// clang-format off
#include "Includes/Common.hlsl"       // game-local: pulls GameCBuffers (LumaGameSettings VideoAutoHDR* fields) + shared Common
#include "Includes/GameBindings.hlsl" // b3/b4, the dgVoodoo masks, ApplyDgvMask
// clang-format on

// Light AutoHDR on movies, with a low peak: Bink is low bitrate, and a higher peak amplifies its block artifacts. It's
// gated on "TONEMAP_TYPE", not on the display mode: "PumboAutoHDR" is a no-op on SDR displays, but not with
// "TONEMAP_TYPE" 0 on scRGB, where it reaches 2.06x.
#ifndef ENABLE_VIDEO_AUTO_HDR
#define ENABLE_VIDEO_AUTO_HDR 1
#endif

Texture2D<float4> t0 : register(t0); // Y' plane
Texture2D<float4> t1 : register(t1); // Chroma plane: which is Cb and which Cr depends on the cb4 matrix
Texture2D<float4> t2 : register(t2); // Chroma plane

SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);

// Named per pass (see "GameBindings.hlsl"): the same cb4 rows are DoF and grade parameters in the post chain.
#define BinkRowR     PsConstants[8]
#define BinkRowG     PsConstants[9]
#define BinkRowB     PsConstants[10]
#define BinkConstant PsConstants[11] // .x = the constant input the matrix's fourth column multiplies, .w = output alpha

// Only TEXCOORD0 (v5.xy, the movie UV) is read.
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

   // The vanilla clamp, which vanilla got for free from the 8-bit UNORM canvas: our fp16 canvas clips nothing.
   rgb = saturate(rgb);

   float3 lin = gamma_to_linear(rgb);
#if ENABLE_VIDEO_AUTO_HDR && TONEMAP_TYPE >= 1
   lin = VideoAutoHDR(lin, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, GamePaperWhiteNits);
#endif
#if UI_DRAW_TYPE >= 2 && TONEMAP_TYPE >= 1
   // The scene passes' pre-scale, so movies land at gameplay brightness after composition rescales by UIPaperWhite.
   // Gated like the scene passes, which write the vanilla value without a pre-scale on "TONEMAP_TYPE" 0. We read the
   // "Settings.hlsl" accessors, not LumaSettings, unlike ME1 2007: they carry the HDR_TONEMAP_* overrides and the devkit
   // white level. The zero guard has to stay.
   lin *= GetUIPaperWhitePreScale(GamePaperWhiteNits, UIPaperWhiteNits, true);
#endif

   o0.rgb = linear_to_gamma(lin); // the canvas is a gamma-space buffer; the composition decodes it at present
   o0.w = BinkConstant.w;         // vanilla alpha (constant)
}
