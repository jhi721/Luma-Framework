// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): backyuv.mat, Bink video, and Dying Light's backyuv_bw.mat (0xAEDA956C), its
// grayscale variant chosen by game state. Three planes of Y'CbCr -> R'G'B', then pow 2.2 (approximate decode to linear for the sRGB
// RTV), then a fade to cb0.rgb by cb0.w (v_menu_movie_fade). Alpha = 1. Blend ONE/ZERO.
// The range depends on the container: bink2w64.dll decodes both Bink 1 and Bink 2, and the engine draws both with these shaders.
// RAD's own conversion (BinkCopyToBuffer), fitted against the raw planes of all 88 non-blank DL videos, is BT.601 with Cb and Cr
// centered at 128: full range for the 39 Bink 2 (KB2i) skill videos (Y' 1.000, Cr->R 1.398, Cb->G -0.346, Cr->G -0.715, Cb->B 1.770,
// rms 0.3 codes), limited range for the 49 Bink 1 (BIKi) ones (intro, menu, cinematics, car and DLC skills; rms 0.7-3.0, 4.1 for
// human_invasion); Dead Island's 12 videos are all Bink 2. Vanilla decodes limited range (Y' 16/256, chroma 127.5) for both, which
// crushed both ends of the Bink 2 ones.
#include "Includes/Common.hlsl"

Texture2D<float4> s_clr_0 : register(t0); // Y'
Texture2D<float4> s_clr_1 : register(t1); // Cb
Texture2D<float4> s_clr_2 : register(t2); // Cr
SamplerState s_clr_0_sampler : register(s0);
SamplerState s_clr_1_sampler : register(s1);
SamplerState s_clr_2_sampler : register(s2);

cbuffer CONST : register(b0)
{
   float4 fade : packoffset(c0); // rgb = fade color, w = v_menu_movie_fade
}

void main(float4 v0 : SV_POSITION0, float2 uv : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   float y = s_clr_0.Sample(s_clr_0_sampler, uv).x;
   float cb = s_clr_1.Sample(s_clr_1_sampler, uv).x - (128.0 / 255.0);
   float cr = s_clr_2.Sample(s_clr_2_sampler, uv).x - (128.0 / 255.0);
   // main.cpp sets CustomData2 = 1 for a Bink 1 video, on every draw of these shaders, so no stale value carries over
   if (LumaData.CustomData2 != 0)
   {
      y = (y - (16.0 / 255.0)) * (255.0 / 219.0);
      cb *= 255.0 / 224.0;
      cr *= 255.0 / 224.0;
   }
   // Full-range BT.601 (Kr 0.299, Kb 0.114)
   const float3 rgb = float3(y + 1.402 * cr, y - 0.344136 * cb - 0.714136 * cr, y + 1.772 * cb);
#if _AEDA956C
   // The equal-weight average of R'G'B' (not a luma)
   const float3 encoded = dot(rgb, 1.0 / 3.0);
#else
   const float3 encoded = rgb;
#endif
   // Vanilla's pow of a negative value was NaN, which the 8 bit target stored as 0, and the target clipped above 1: saturate first is
   // the same result without the NaN on an fp16 target
   float3 color = pow(saturate(encoded), 2.2);
#if TONEMAP_TYPE >= 1
   // Video white lands at the game paper white; PumboAutoHDR no-ops in SDR output
   color = VideoAutoHDR(color, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
#endif
   color = lerp(color, fade.rgb, fade.w);
   // main.cpp sets CustomData1 = 1 on the back buffer, which the composition scales by UI Paper White (UI_DRAW_TYPE 2); on the scene
   // target the final copy pre-scales it
   o0.rgb = LumaData.CustomData1 != 0 ? color * GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true) : color;
   o0.a = 1;
}
