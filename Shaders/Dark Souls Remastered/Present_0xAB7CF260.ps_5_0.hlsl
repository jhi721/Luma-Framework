// Dark Souls Remastered - present (exe embedded, immediate context): the canvas through the brightness setting's 256x1 LUT (applied to
// encoded values, identity at the default 5) into the swapchain. The original maps each channel to the texel centre (x * 255/256 +
// 0.5/256) and point samples R from LUT.r, G from LUT.g, B from LUT.b: an exact 8 bit lookup. Alpha 1. SDR keeps it, interpolated.
// HDR: the setting is ignored (as RenoDX does), the paper white sliders own brightness. The LUT would clip the canvas at 1 and
// quantize it to 8 bits, and its curve (floor(255 * x^k), k 1.835 at brightness 0) carried as a power past 1 pushes the highlights,
// already display mapped to the peak, beyond it (k > 1) or short of it (k < 1). Composition then decodes gamma 2.2.
// The output dither comes last, here: after SMAA, RCAS and the UI (RCAS-5). Not with TONEMAP_TYPE 0, the vanilla reference.
#include "Includes/Common.hlsl"
#include "Includes/Tonemap.hlsl"

SamplerState g_TextureSampler_s : register(s0);
Texture2D<float4> g_Texture : register(t0);
Texture1D<float4> g_GammaTexture : register(t1);

void main(float4 v0 : SV_Position0, float2 v1 : TEXCOORD0, out float4 o0 : SV_Target0)
{
   const float3 canvas = g_Texture.Sample(g_TextureSampler_s, v1.xy).rgb;
   float3 color;
   [branch] if (IsHdr())
   {
      // Below 0 stays clipped, as the UNORM canvas and swapchain did
      color = max(0.0, canvas);
   }
   else
   {
      // The original's lookup, linearly interpolated between texels: the point sampled texel at every 8 bit code (to fp16 rounding),
      // in between the fp16 canvas' gradient instead of a requantization to 8 bits. s1 is point, so the lerp is manual.
      const float3 texel = saturate(canvas) * 255.0;
      const int3 texel0 = int3(texel);
      const int3 texel1 = min(texel0 + 1, 255);
      const float3 lut0 = float3(g_GammaTexture.Load(int2(texel0.r, 0)).r, g_GammaTexture.Load(int2(texel0.g, 0)).g, g_GammaTexture.Load(int2(texel0.b, 0)).b);
      const float3 lut1 = float3(g_GammaTexture.Load(int2(texel1.r, 0)).r, g_GammaTexture.Load(int2(texel1.g, 0)).g, g_GammaTexture.Load(int2(texel1.b, 0)).b);
      color = lerp(lut0, lut1, texel - texel0);
   }
#if TONEMAP_TYPE >= 1
   if (LumaSettings.GameSettings.Dithering > 0.5)
   {
      ApplyOutputDithering(color, v1.xy, true, LumaSettings.DisplayMode != 0, LumaSettings.UIPaperWhiteNits);
      color = max(0.0, color);
   }
#endif
   o0 = float4(color, 1.0);
}
