// Thief: The Dark Project Remastered - KEX movie decode (Y'CbCr -> R'G'B' into an RGBA8 1080p target, then blitted raw onto the swapchain
// by "default" 0x9D7C808A): 0x15447A94 "yuvMovieDisplay_R" (three R8 planes), 0x89812884 "yuvMovieDisplay_RG" (Y' plane + CbCr plane).
// Vanilla decodes every video with the BT.601 matrix. The 1920 wide webm are tagged (and encoded) BT.709; the rest (1440x1080
// b18/credits, the SD vault originals) are untagged or tagged BT.601 and encoded BT.601. All are limited range.
#include "Includes/Common.hlsl"

Texture2D<float4> tYUVSamp0 : register(t0); // Y'
Texture2D<float4> tYUVSamp1 : register(t1); // Cb (R), CbCr (RG)
SamplerState sampler_tYUVSamp0 : register(s0);
SamplerState sampler_tYUVSamp1 : register(s1);
#if _15447A94
Texture2D<float4> tYUVSamp2 : register(t2); // Cr
SamplerState sampler_tYUVSamp2 : register(s2);
#endif

float4 main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0, float4 vertexColor : COLOR0) : SV_TARGET
{
   const float luma = tYUVSamp0.SampleLevel(sampler_tYUVSamp0, uv, 0).x;
#if _15447A94
   const float cb = tYUVSamp1.SampleLevel(sampler_tYUVSamp1, uv, 0).x;
   const float cr = tYUVSamp2.SampleLevel(sampler_tYUVSamp2, uv, 0).x;
#else
   const float2 cbcr = tYUVSamp1.SampleLevel(sampler_tYUVSamp1, uv, 0).xy;
   const float cb = cbcr.x;
   const float cr = cbcr.y;
#endif
   // The Y' plane has the video's own size: 1920 wide = BT.709, narrower = BT.601 (YUVtoRGB types 1 and 3, both limited range)
   uint luma_width, luma_height;
   tYUVSamp0.GetDimensions(luma_width, luma_height);
   // The vanilla UNORM target clipped the result
   float3 color = saturate(YUVtoRGB(luma, cr, cb, luma_width >= 1920 ? 1 : 3));

   color = gamma_to_linear(color);
   // PumboAutoHDR also no-ops in SDR output (peak == paper white)
   color = VideoAutoHDR(color, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   return float4(linear_to_gamma(color * GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true)), 1.0);
}
