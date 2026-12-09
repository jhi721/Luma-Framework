// Dark Souls Remastered - Bink movie pass (exe embedded, immediate context): the Y' and the two half resolution chroma planes (R8) ->
// R'G'B' into a back buffer aspect BGRA8 target (fp16 once upgraded), which the textured UI pass (UI_0x809881A3.ps_5_0.hlsl) then alpha
// blends onto the gamma canvas. Bink sets the conversion matrix in cb0, so its range and coefficients are runtime data.
// Transcribed, then the vanilla UNORM clamp (the upgraded target would keep the under/overshoot), a light PumboAutoHDR and the
// UI_DRAW_TYPE 2 pre-scale (the movie at the game paper white, as Mirror's Edge's).
#include "Includes/Common.hlsl"

cbuffer cb0 : register(b0)
{
   float4 cb0[5]; // c4 Y' column, c1 t1 column, c2 t2 column, c3 constant column; the sum times c0 (w: alpha)
}

Texture2D<float4> t0 : register(t0); // Y'
Texture2D<float4> t1 : register(t1); // chroma plane
Texture2D<float4> t2 : register(t2); // chroma plane
SamplerState s0_s : register(s0);

void main(float4 v0 : SV_Position0, float4 v1 : TEXCOORD0, out float4 o0 : SV_Target0)
{
   const float4 color = cb0[0] * (t0.Sample(s0_s, v1.xy).x * cb0[4] + t1.Sample(s0_s, v1.zw).x * cb0[1] + t2.Sample(s0_s, v1.zw).x * cb0[2] + cb0[3]);

   float3 rgb = gamma_to_linear(saturate(color.rgb));
   rgb = VideoAutoHDR(rgb, LumaSettings.DisplayMode == 1 && LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   o0 = float4(linear_to_gamma(rgb * GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true)), saturate(color.a));
}
