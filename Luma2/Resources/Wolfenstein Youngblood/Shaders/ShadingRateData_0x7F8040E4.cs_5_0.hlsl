// Wolfenstein: Youngblood, "computeshadingratedata": how much detail each 16x16 tile of the tonemapped image has, from which the next frame's shading
// rates come. As the game's, but the canvas is clipped at 1 as it was: above, the sums of 16 bits would overflow into each other.
#include "Includes/Common.hlsl"

cbuffer _instanceUniforms_ubo : register(b0, space0)
{
   float4 ShadingRateParms1; // x: how much less the dark counts
   float4 ShadingRateParms3; // z: the normals' influence
}

GAME_TEXTURE(CanvasMap, 0, 1)
GAME_TEXTURE(SpecularMap, 0, 2) // Color, smoothness
GAME_TEXTURE(NormalMap, 0, 3) // Octahedral
[[vk::image_format("rgb10a2")]] RWTexture2D<float4> Target : register(u4, space0);

groupshared uint GroupContrast;
groupshared uint GroupDifferences; // Along x, along y in the upper half
groupshared uint GroupSpecular;
groupshared uint GroupSmoothness;

// The game's approximation of the canvas' relative luminance: gamma 2 and the BT.601 weights
float GetApproximateLuminance(int2 texel)
{
   const float3 canvas = min(CanvasMap.Load(int3(texel, 0)).rgb, 1.0);
   return dot(canvas * canvas, float3(0.299, 0.587, 0.114));
}

// Smoothness, strongest channel
float2 GetSpecular(int2 texel)
{
   const float4 specular = SpecularMap.Load(int3(texel, 0));
   return float2(sqr(specular.a * 2.0 - 1.0), max3(specular.rgb));
}

float3 GetNormal(int2 texel)
{
   return DecodeNormal(NormalMap.Load(int3(texel, 0)).xy);
}

[numthreads(8, 4, 1)] void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
   if (index == 0)
   {
      GroupContrast = 0;
      GroupDifferences = 0;
      GroupSpecular = 0;
      GroupSmoothness = 0;
   }
   GroupMemoryBarrierWithGroupSync();

   const int2 texel = int2((group.xy << 4u) + (local.xy << uint2(1, 2)));
   const float4 upper = float4(GetApproximateLuminance(texel), GetApproximateLuminance(texel + int2(1, 0)), GetApproximateLuminance(texel + int2(0, 1)), GetApproximateLuminance(texel + int2(1, 1)));
   const float4 lower = float4(GetApproximateLuminance(texel + int2(0, 2)), GetApproximateLuminance(texel + int2(1, 2)), GetApproximateLuminance(texel + int2(0, 3)), GetApproximateLuminance(texel + int2(1, 3)));
   const float3 outer = float3(GetApproximateLuminance(texel + int2(2, 1)), GetApproximateLuminance(texel + int2(2, 3)), GetApproximateLuminance(texel + int2(1, 4)));
   const float4 smallest = min(upper, lower);
   const float darkness = 1.0 - saturate((min(min(smallest.x, smallest.y), min(smallest.z, smallest.w)) - 0.05) * 50.0);
   // The game takes the smallest value of the two texels as the base of a difference, and this on top
   const float bias = ShadingRateParms1.x * darkness;

   const float4 centers = float4(upper.x, upper.w, lower.x, lower.w);
   const float4 right = float4(upper.y, outer.x, lower.y, outer.y);
   const float4 below = float4(upper.z, lower.y, lower.z, outer.z);
   const float4 differencesX = abs(right - centers);
   const float4 differencesY = abs(below - centers);
   const float4 contrasts = max(differencesX / (min(right, centers) + bias), differencesY / (min(below, centers) + bias));

   const float2 specular = max(max(GetSpecular(texel), GetSpecular(texel + int2(1, 1))), max(GetSpecular(texel + int2(2, 0)), GetSpecular(texel + int2(3, 1))));
   const float flatness = saturate(min(dot(GetNormal(texel), GetNormal(texel + int2(1, 1))), dot(GetNormal(texel + int2(2, 0)), GetNormal(texel + int2(3, 1)))));
   const float contrast = max(max(contrasts.x, contrasts.y), max(contrasts.z, contrasts.w)) * lerp(2.0, 1.0, flatness);

   InterlockedMax(GroupContrast, asuint(contrast));
   InterlockedAdd(GroupDifferences, (uint(dot(differencesY, 255.0)) << 16u) | uint(dot(differencesX, 255.0)));
   InterlockedMax(GroupSmoothness, asuint(specular.x + (1.0 - flatness) * specular.y * ShadingRateParms3.z));
   InterlockedMax(GroupSpecular, asuint(specular.y + (1.0 - flatness) * specular.y * ShadingRateParms3.z));
   GroupMemoryBarrierWithGroupSync();

   if (index == 0)
   {
      const float2 differences = float2(GroupDifferences & 0xFFFFu, GroupDifferences >> 16u) + 1.0;
      const float smoothness = saturate((asfloat(GroupSmoothness) - 0.2) * 2.0);
      Target[group.xy] = float4(asfloat(GroupContrast) / 4.0, smoothness, smoothness * saturate((asfloat(GroupSpecular) - 0.2) / 0.8), step(1.75, differences.x / differences.y));
   }
}
