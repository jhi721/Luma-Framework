// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): tonemapping.mat (render_loop.ppfx, after glow), the only tonemap, with
// the same hash in all three games. 1_RG11B10F_A (scene-referred linear) * exposure -> extended Reinhard on relative luminance +
// glow -> 1_RGBA8_SRGB_B (sRGB RTV: the output is linear, 1 = SDR white; Luma mirrors the target as R16G16B16A16_FLOAT, which
// keeps the values above 1).
#include "Includes/Common.hlsl"

Texture2D<float4> s_clr : register(t0);      // 1_RG11B10F_A, HDR scene
Texture2D<float4> s_exposure : register(t1); // LUM_16x16_A texel (0, 0): exposure multiplier from avg.mat
Texture2D<float4> s_glow : register(t2);     // 4_RG11B10F_C, glow + lens flares
SamplerState s_clr_sampler : register(s0);
SamplerState s_exposure_sampler : register(s1);
SamplerState s_glow_sampler : register(s2);

cbuffer CONST : register(b0)
{
   // x = f_pp_auto_exposure_white_inv_sqr (a), y = f_pp_glow_factor, z = c (the curve's constant term).
   // s = (a Y + c) / (c Y + c) = (1 + k Y) / (1 + Y) with k = a / c: Reinhard extended with white W = 1 / sqrt(k)
   float4 tonemap_params : packoffset(c0);
}

void main(float4 v0 : SV_POSITION0, float2 uv : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   float3 glow = s_glow.SampleLevel(s_glow_sampler, uv, 0).rgb * tonemap_params.y;
   float exposure = s_exposure.SampleLevel(s_exposure_sampler, float2(0, 0), 0).x;
   float4 scene = s_clr.SampleLevel(s_clr_sampler, uv, 0);
   float3 color = scene.rgb * exposure;
   o0.a = scene.a;
   // Relative luminance: linear BT.709/sRGB primaries, rounded weights
   float luminance = dot(float3(0.2125, 0.7154, 0.0721), color);
   float2 ratio = luminance * tonemap_params.xz + tonemap_params.zz;
   float scale = ratio.x / ratio.y;

#if TONEMAP_TYPE <= 0
   // Vanilla: one luminance ratio scales RGB, glow goes on after the curve, then the 8 bit target's per channel clip
   o0.rgb = saturate(color * scale + glow);
#else
   // F(Y) = Y (1 + k Y) / (1 + Y) is concave in linear light for k < 1 (F'' = -2 (1 - k) / (1 + Y)^3): above mid gray it continues
   // along its tangent there (the pivot rule for concave curves), so the highlights the vanilla clip flattened keep their range.
   // Identity to vanilla below mid gray. max() keeps vanilla where a k >= 1 curve would bend above its tangent.
   [branch] if (luminance > MidGray)
   {
      const float k = tonemap_params.x / tonemap_params.z;
      const float curve_at_pivot = MidGray * (1.0 + k * MidGray) / (1.0 + MidGray);
      const float slope_at_pivot = k + (1.0 - k) / sqr(1.0 + MidGray);
      scale = max(scale, (curve_at_pivot + slope_at_pivot * (luminance - MidGray)) / luminance);
   }
   color = (color * scale + glow) * LumaSettings.GameSettings.Exposure;

   // The grade sliders act on the scene only: the UI draws later on the same target
   [branch] if (LumaSettings.DisplayMode == 1)
   {
      const float contrast = LumaSettings.GameSettings.Contrast;
      [branch] if (contrast != 1.0)
      {
         color *= pow(max(GetLuminance(color, CS_BT709), FLT_MIN) / MidGray, contrast - 1.0);
      }
      const float saturation = LumaSettings.GameSettings.Saturation;
      [branch] if (saturation != 1.0)
      {
         color = Saturation(color, saturation, CS_BT709);
      }
   }
   // The vanilla upper clip goes; the lower one stays (the post chain and the history blends expect non negative values)
   o0.rgb = max(0.0, color);
#endif
}
