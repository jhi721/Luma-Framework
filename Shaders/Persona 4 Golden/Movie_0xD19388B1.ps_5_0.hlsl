// Persona 4 Golden - "movie_frag", the videos: three planes of Y'CbCr to R'G'B', drawn onto Final's target like the UI. Every video is VP9
// tagged SMPTE 170M (the BT.601 matrix) in limited range, and vanilla decodes them as that.
// The math is vanilla up to the clip that the RGBA8 target did, besides the neutral chroma code and the wrapped edges, which we fix. After
// that come Video AutoHDR and the UI paper white pre-scale.
#include "Includes/Common.hlsl"

cbuffer psConstant3 : register(b2)
{
   float3 uRGB : packoffset(c0);
   float tmp : packoffset(c0.w);
   float4 uFlags : packoffset(c1);
   float4 uRGBcol : packoffset(c2);
}

SamplerState g_sampler : register(s0);
Texture2D<float4> g_texture_0 : register(t0); // Y'
Texture2D<float4> g_texture_1 : register(t1); // Cb
Texture2D<float4> g_texture_2 : register(t2); // Cr

// The game's sampler wraps, so when upscaled the edges of the frame blended with the opposite side
float SamplePlane(Texture2D<float4> plane, float2 uv)
{
   float2 size;
   plane.GetDimensions(size.x, size.y);
   return plane.Sample(g_sampler, clamp(uv, 0.5 / size, 1.0 - 0.5 / size)).x;
}

void main(
    float4 v0 : COLOR0,
    float2 uv : TEXCOORD0,
    float in_v1_z : TEXCOORD1,
    out float4 o0 : SV_TARGET0)
{
   if (uFlags.y == 1.0 && v0.a == 0.0)
      discard;
   const float luma = (SamplePlane(g_texture_0, uv) - 16.0 / 255.0) * (255.0 / 219.0);
   const float cb = SamplePlane(g_texture_1, uv) - 128.0 / 255.0; // Vanilla used 0.5, which gave grays a slight magenta tint
   const float cr = SamplePlane(g_texture_2, uv) - 128.0 / 255.0;
   float3 color = float3(luma + 1.596 * cr, luma - 0.392 * cb - 0.813 * cr, luma + 2.017 * cb);
   color *= (v0.rgb - 0.5) * uRGB + 0.5;
   if (uRGBcol.w > 0.0)
   {
      color = (color - 0.5) * uRGBcol.rgb * 1.1 + 0.5;
   }

   color = gamma_to_linear(saturate(color));
   // No-op in SDR output (peak == paper white)
   color = VideoAutoHDR(color, LumaSettings.GameSettings.VideoAutoHDREnable > 0.5, LumaSettings.GameSettings.VideoAutoHDRBoost, LumaSettings.GamePaperWhiteNits);
   o0.rgb = linear_to_gamma(color * GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true));
   o0.a = saturate(v0.a);
}
