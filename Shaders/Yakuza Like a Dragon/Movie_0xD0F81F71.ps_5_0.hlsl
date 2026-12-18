// Yakuza: Like a Dragon - ps_ui_movie: a decoded movie frame onto the canvas, with the game's HSL lightness power, sRGB encoded.
// clang-format off
// "Common.hlsl" first: it defines the game's settings struct
#include "Includes/Common.hlsl"
#include "Includes/Canvas.hlsl"
// clang-format on

cbuffer cb9 : register(b9)
{
   float4 cb9[1]; // x: lightness (0.5 = neutral)
}

Texture2D<float4> t0 : register(t0);
SamplerState s0_s : register(s0);

void main(float4 v0 : COLOR0, float2 v1 : TEXCOORD0, out float4 o0 : SV_Target0)
{
   const float4 color = saturate(v0 * t0.Sample(s0_s, v1));
   const float3 graded = saturate(ApplyHSLLightnessPower(gamma_sRGB_to_linear(color.rgb), 1.0 / (cb9[0].x + 0.5)));
   // The present decodes the canvas with a 2.2 power
   float3 displayLinear = CanvasToDisplay(gamma_to_linear(linear_to_sRGB_gamma(graded)));
   displayLinear = VideoAutoHDR(displayLinear, IsHdr() && LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   o0 = float4(EncodeCanvas(displayLinear), color.a);
}
