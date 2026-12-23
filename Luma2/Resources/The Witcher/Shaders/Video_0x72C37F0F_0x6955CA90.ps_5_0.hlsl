// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings (VideoAutoHDR*) before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "Includes/Compat/DgVoodoo.hlsl"

// The Witcher EE Bink movie pass ("_yuv2rgb_.bfx" ps_2_0; dgVoodoo 2.87.x ps_5_0 0x72C37F0F, 2.81.3 ps_4_0 0x6955CA90, with the
// same registers), Y'CbCr to R'G'B' straight onto the canvas. Transcribed from the translated disassembly, then the vanilla clamp
// (the 8-bit canvas gave it, the fp16 mirror doesn't) and a light PumboAutoHDR (Mass Effect 2007's). The canvas stays gamma encoded,
// 1 = paper white, and the end of the frame maps it ("FinishCanvas").

// Light AutoHDR on movies. We keep the peak low: Bink is low bitrate, and a higher peak amplifies its block artifacts.
// PumboAutoHDR does nothing in SDR (display peak == paper white), so no display branch is needed.
#ifndef ENABLE_VIDEO_AUTO_HDR
#define ENABLE_VIDEO_AUTO_HDR 1
#endif

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo's own constants: the texture format emulation masks, one (and, or) pair per sampler, s0 at 44/45
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants, c<N> at cb4[N] for pixel shaders; c8-c10 are the Y'CbCr to R'G'B' rows
}

Texture2D<float4> t0 : register(t0); // Y plane
Texture2D<float4> t1 : register(t1); // chroma plane
Texture2D<float4> t2 : register(t2); // chroma plane

SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);

// Full dgVoodoo interpolator set; v5 = TEXCOORD0 (Y) and v6 = TEXCOORD1 (chroma planes) carry the UVs
void main(DGV_MAIN_SIGNATURE)
{
   float4 yuv1;
   yuv1.x = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]).x;
   yuv1.y = ApplyDgvMask(t1.Sample(s1_s, v6.xy), cb3[46], cb3[47]).x;
   yuv1.z = ApplyDgvMask(t2.Sample(s2_s, v6.xy), cb3[48], cb3[49]).x;
   yuv1.w = 1.0;
   float3 rgb = float3(dot(cb4[8], yuv1), dot(cb4[9], yuv1), dot(cb4[10], yuv1));

   rgb = saturate(rgb);
#if ENABLE_VIDEO_AUTO_HDR
   if (LumaSettings.GameSettings.VideoAutoHDREnable > 0.5)
   {
      rgb = linear_to_gamma(VideoAutoHDR(gamma_to_linear(rgb), true, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits));
   }
#endif
   o0 = float4(rgb, 1.0);
}
