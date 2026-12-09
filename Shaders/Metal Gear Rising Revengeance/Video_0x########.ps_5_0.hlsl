// clang-format off
#include "Includes/Common.hlsl" // game-local: LumaGameSettings (VideoAutoHDR*) before the shared Settings.hlsl, keep FIRST
// clang-format on
#include "../Includes/DgVoodoo.hlsl"

// MGR:R's CRI movie pass "hwshaderpftyuv" (shader2.dat; dgVoodoo 2.87.5 -> ps_5_0 0x43A3099D, 2.81.3 -> ps_4_0 0xCB8F6735, without
// alpha test) and its variants below ("shader_hashes_Video" in main.cpp), transcribed from the translated disassembly: BT.601
// limited range Y'CbCr to R'G'B' (dgVoodoo reads the planes from .w), times g_MatrialColor (c62 = cb4[70], the fade).
// In game the cutscenes draw it into the canvas, and the title screen's movie into the scene target before the UI (the alpha plane
// variant). Then comes the vanilla clamp: the 8-bit targets clipped the conversion's undershoot and overshoot, which the fp16
// mirrors keep. In HDR a light PumboAutoHDR ("VideoAutoHDR") follows. The targets are gamma encoded with 1 = UI paper white
// (UI_DRAW_TYPE 2: the composition scales the canvas by it).

cbuffer cb3 : register(b3)
{
   float4 cb3[77]; // dgVoodoo state: one (and, or) mask pair per sampler from [44], [8].z the alpha test reference (uint)
}

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // D3D9 constants at c<N> = cb4[N + 8]
}

Texture2D<float4> t0 : register(t0); // Y'
Texture2D<float4> t1 : register(t1); // Cb
Texture2D<float4> t2 : register(t2); // Cr
Texture2D<float4> t3 : register(t3); // alpha (VIDEO_ALPHA_PLANE)

SamplerState s0_s : register(s0);
SamplerState s1_s : register(s1);
SamplerState s2_s : register(s2);
SamplerState s3_s : register(s3);

// Each hash pair is dgVoodoo 2.87.5's ps_5_0 translation and 2.81.3's ps_4_0 one.
// 1: "hwshaderpftyuva" (0x71B4A727 without alpha test), alpha from a fourth plane instead of 1
#if _71B4A727 || _5ECDABD2 || _6CF5789C || _CB0CA537 || _52502A77 || _3BC2AB1A
#define VIDEO_ALPHA_PLANE 1
#else
#define VIDEO_ALPHA_PLANE 0
#endif
// dgVoodoo's alpha test (see "DgvAlphaTest"): 0 none, 1 GREATEREQUAL, 2 GREATER. Seen in game: the cutscenes' 0xC1C26B88 and the
// title screen movie's 0x52502A77.
#if _0CFBCBEF || _D4EC8EAC || _6CF5789C || _CB0CA537
#define VIDEO_ALPHA_TEST 1
#elif _C1C26B88 || _D2DA2E53 || _52502A77 || _3BC2AB1A
#define VIDEO_ALPHA_TEST 2
#else
#define VIDEO_ALPHA_TEST 0
#endif

void main(DGV_MAIN_SIGNATURE)
{
   const float y_prime = ApplyDgvMask(t0.Sample(s0_s, v5.xy), cb3[44], cb3[45]).w - 0.0625;
   const float cb = ApplyDgvMask(t1.Sample(s1_s, v5.xy), cb3[46], cb3[47]).w - 0.5;
   const float cr = ApplyDgvMask(t2.Sample(s2_s, v5.xy), cb3[48], cb3[49]).w - 0.5;
   float4 color;
   color.r = y_prime * 1.164 + cr * 1.596;
   color.g = y_prime * 1.164 + (cb * -0.392 - cr * 0.813);
   color.b = y_prime * 1.164 + cb * 2.017;
#if VIDEO_ALPHA_PLANE
   color.a = ApplyDgvMask(t3.Sample(s3_s, v5.xy), cb3[50], cb3[51]).w;
#else
   color.a = 1.0;
#endif
   o0 = color * cb4[70];

   DgvAlphaTest(o0.a, cb3[8].z, VIDEO_ALPHA_TEST);

   o0 = saturate(o0);
   [branch] if (LumaSettings.DisplayMode == 1 && LumaSettings.GameSettings.VideoAutoHDREnable > 0.5)
   {
      o0.rgb = linear_to_gamma(VideoAutoHDR(gamma_to_linear(o0.rgb), true, LumaSettings.GameSettings.VideoAutoHDRBoost, UIPaperWhiteNits));
   }
}
