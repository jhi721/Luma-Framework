// The Bink movie pass (Y'CbCr -> R'G'B'), of the two "Video*.ps_5_0.hlsl". BINK_ALPHA: the variant with a 4th plane for the alpha.
// Movies are drawn straight onto the back buffer, after the tonemap's place. Upgraded, it no longer clamps the matrix's overshoot: that is
// restored before the light AutoHDR.
#include "Includes/Common.hlsl"

Texture2D<float4> LumaPlane : register(t0); // Y'
Texture2D<float4> FirstChromaPlane : register(t1);
Texture2D<float4> SecondChromaPlane : register(t2);
SamplerState LumaSampler : register(s0);
SamplerState FirstChromaSampler : register(s1);
SamplerState SecondChromaSampler : register(s2);
#if BINK_ALPHA
Texture2D<float4> AlphaPlane : register(t3);
SamplerState AlphaSampler : register(s3);
#endif

cbuffer PixelConstants : register(b0)
{
   float4 ToRed : packoffset(c0);
   float4 ToGreen : packoffset(c1);
   float4 ToBlue : packoffset(c2);
   float4 Consts : packoffset(c3); // x: the matrix's constant column, w: alpha
}

float4 main(float2 uv : TEXCOORD0) : SV_Target0
{
   const float4 encoded = float4(LumaPlane.Sample(LumaSampler, uv).x, FirstChromaPlane.Sample(FirstChromaSampler, uv).x, SecondChromaPlane.Sample(SecondChromaSampler, uv).x, Consts.x);
   float3 color = gamma_to_linear(saturate(float3(dot(ToRed, encoded), dot(ToGreen, encoded), dot(ToBlue, encoded))));
   // Also a no-op in SDR output (peak == paper white)
   color = VideoAutoHDR(color, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   color = linear_to_gamma(color * GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true));
#if BINK_ALPHA
   return float4(color, AlphaPlane.Sample(AlphaSampler, uv).x * Consts.w);
#else
   return float4(color, Consts.w);
#endif
}
