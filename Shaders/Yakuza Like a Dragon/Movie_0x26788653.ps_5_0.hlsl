// Yakuza: Like a Dragon - ps_overlay_movie: a decoded movie frame onto the canvas, its alpha a weighted sum of its color (cb9 c0).
// clang-format off
// "Common.hlsl" first: it defines the game's settings struct
#include "Includes/Common.hlsl"
#include "Includes/Canvas.hlsl"
// clang-format on

cbuffer cb9 : register(b9)
{
   float4 cb9[1];
}

Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

[earlydepthstencil] void main(float2 v0 : TEXCOORD0, out float4 o0 : SV_Target0) {
   const float3 color = t0.Sample(s0_s, v0).rgb;
   // sRGB code values, which the present decodes with a 2.2 power, as for ps_ui_movie
   float3 displayLinear = CanvasToDisplay(gamma_to_linear(saturate(color)));
   displayLinear = VideoAutoHDR(displayLinear, IsHdr() && LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   o0 = float4(EncodeCanvas(displayLinear), saturate(dot(float4(color, 1.0), cb9[0])));
}
