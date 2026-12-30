// Yakuza: Like a Dragon - ps_render_fb (0x814A9A6B) and ps_render_fb_2x2 (0xB6329509, a 2x2 average): the canvas, with the UI on it,
// through the game's color matrix into the swapchain: sRGB encoded in SDR, code values for a 2.2 decode ("CanvasToDisplay") in HDR.
// With "TONEMAP_TYPE" >= 1 the game's "Screen Brightness" is ignored: its gamma pivots on 1, so "brighter" would dim the HDR highlights, and
// the paper whites do its job.
// clang-format off
// "Common.hlsl" first: it defines the game's settings struct
#include "Includes/Common.hlsl"
#include "Includes/Canvas.hlsl"
// clang-format on

cbuffer cb9 : register(b9)
{
   float4 cb9[5]; // c0 x: gamma ("Screen Brightness", 0.5 to 1.5), y: black offset, c1 y: flags (1 = 2.2 to 2.4), zw: half a texel (2x2), c2-c4: color matrix
}

Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

void main(linear noperspective float2 v0 : TEXCOORD0, out float4 o0 : SV_Target0)
{
#if _B6329509
   const float2 offset = cb9[1].zw;
   const float3 canvas = 0.25 * (t0.Sample(s0_s, v0 - offset).rgb + t0.Sample(s0_s, v0 + float2(offset.x, -offset.y)).rgb + t0.Sample(s0_s, v0 + float2(-offset.x, offset.y)).rgb + t0.Sample(s0_s, v0 + offset).rgb);
#else
   const float3 canvas = t0.Sample(s0_s, v0).rgb;
#endif
   float3 color = gamma_to_linear(max(0.0, canvas));
   color = float3(dot(cb9[2].xyz, color), dot(cb9[3].xyz, color), dot(cb9[4].xyz, color));
#if TONEMAP_TYPE >= 1
   color = max(0.0, color);
#else
   color = pow(max(0.0, cb9[0].y + color), 1.0 / cb9[0].x);
#endif
   if (asuint(cb9[1].y) & 1u)
   {
      color = pow(color, 2.2 / 2.4);
   }
   [branch] if (IsHdr())
   {
      // The code values of "CanvasToDisplay()" for a 2.2 decode. The glow can push the canvas, display mapped already, past the peak:
      // one scale holds it there.
      const float peak = max(LumaSettings.PeakWhiteNits, LumaSettings.GamePaperWhiteNits) / max(LumaSettings.UIPaperWhiteNits, 1.0);
      color = CanvasToDisplay(color);
      color = linear_to_gamma(color * min(1.0, peak / max(max3(color), FLT_MIN)));
   }
   else
   {
      color = saturate(linear_to_sRGB_gamma(color));
   }
#if TONEMAP_TYPE >= 1
   if (LumaSettings.GameSettings.Dithering > 0.5)
   {
      ApplyOutputDithering(color, v0, true, LumaSettings.DisplayMode != 0, LumaSettings.UIPaperWhiteNits);
      color = max(0.0, color);
   }
#endif
   o0 = float4(color, 1.0);
}
