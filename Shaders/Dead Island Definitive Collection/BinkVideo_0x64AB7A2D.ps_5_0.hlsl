// Dead Island DE / Riptide DE: backyuv.mat, Bink video. Three planes of Y'CbCr -> R'G'B', then pow 2.2 (approximate decode to linear
// for the sRGB RTV), then a fade to cb0.rgb by cb0.w (v_menu_movie_fade). Alpha = 1. Blend ONE/ZERO.
// Vanilla decodes limited-range BT.601, which crushed both ends: the Bink 2 planes are full range. RAD's own conversion
// (bink2w64.dll BinkCopyToBuffer) fitted against the raw planes of all 12 videos of both games is full-range BT.601 with chroma centered
// at 128 (Y' 1.000, Cr->R 1.400, Cb->G -0.344, Cr->G -0.714, Cb->B 1.772, rms <= 1.3 codes).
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
   const float y = s_clr_0.Sample(s_clr_0_sampler, uv).x;
   const float cb = s_clr_1.Sample(s_clr_1_sampler, uv).x - (128.0 / 255.0);
   const float cr = s_clr_2.Sample(s_clr_2_sampler, uv).x - (128.0 / 255.0);
   // Full-range BT.601 (Kr 0.299, Kb 0.114)
   const float3 rgb = float3(y + 1.402 * cr, y - 0.344136 * cb - 0.714136 * cr, y + 1.772 * cb);
   // Vanilla's pow of a negative R'G'B' was NaN, which the 8 bit target stored as 0, and the target clipped above 1: saturate first is
   // the same result without the NaN on an fp16 target
   float3 color = pow(saturate(rgb), 2.2);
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
