// DOOM Eternal, "computecopyimage2dtobuffer": the final image to a buffer of 8 bit BGRA texels, for the game's screenshots. As the game's, but Luma's
// image goes above 1, which wrapped around, and its scene is scaled by game / UI paper white.
#include "Includes/Common.hlsl"
#include "Includes/Tonemap/Reinhard.hlsl"

cbuffer instanceUniforms : register(b0, space1)
{
   float4 CopyImageParms; // The size, as integers
}

[[vk::image_format("unknown")]] RWTexture2D<float4> Source : register(u1, space1);
RWStructuredBuffer<uint> Target : register(u2, space1);

// Rolls off what goes above 0.8, by the largest channel: the display's peak ends at 1
float3 RollOffHighlights(float3 color, float sceneWhite)
{
   static const float ShoulderStart = 0.8;
   const float peak = max(max(GetGammaCanvasPeak(LumaSettings.UIPaperWhiteNits), 1.0) / sceneWhite, 1.0);
   color = max(0.0, color);
   const float highest = max3(color);
   return highest > ShoulderStart ? color * (Reinhard::ReinhardAdvanced(highest, ShoulderStart, peak).x / highest) : color;
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const uint2 size = asuint(CopyImageParms.xy);
   if (all(id.xy < size))
   {
      const float sceneWhite = GetSceneWhite(); // The final pass' scale, with "HDRTonemap" 0 too
      float3 color = Source[id.xy].rgb / sceneWhite;
      if (TONEMAP_TYPE >= 1 && LumaSettings.DisplayMode == 1)
      {
         color = RollOffHighlights(color, sceneWhite);
      }
      const uint3 texel = uint3(saturate(color) * 255.0 + 0.5); // Rounded, as the game's 8 bit swapchain had done before its shader
      Target[id.x + id.y * size.x] = 0xFF000000u | (texel.r << 16) | (texel.g << 8) | texel.b;
   }
}
