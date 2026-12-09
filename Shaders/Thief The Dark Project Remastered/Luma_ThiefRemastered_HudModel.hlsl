// The model pixel shader (0xEE699988, DarkMD / MM / EMMModel) for its HUD draws: the light gem and the health shields are 3D models
// drawn onto the swapchain after DarkCC, lit above 1 (the gem reaches ~1.5). The 8 bit back buffer clipped them at 1; on the fp16 one
// they roll off to 1 (1 = UI paper white), in SDR and HDR. main.cpp binds it in place of the game's shader for the draws after DarkCC:
// the world's draws keep the original, whose values above 1 the display map takes.
// clang-format off
#include "Includes/Common.hlsl"
#include "Includes/DisplayMap.hlsl" // TONEMAP_TYPE, GammaCanvasDisplayMapSDR
// clang-format on

Texture2D<float4> tBaseTexture : register(t0);
TextureCube<float4> tCubeMap : register(t4);
Texture2D<float4> tAlphaIncidenceMap : register(t5);
Texture2D<float4> tColorIncidenceMap : register(t6);
SamplerState sampler_tBaseTexture : register(s0);
SamplerState sampler_tCubeMap : register(s4);
SamplerState sampler_tAlphaIncidenceMap : register(s5);
SamplerState sampler_tColorIncidenceMap : register(s6);

cbuffer RenderView : register(b0)
{
   float4 renderViewMatrices[52];
   float3 uViewOrigin;
}

cbuffer DarkMaterial_Params : register(b1)
{
   float4 UVMatrix[3]; // float3x3, one column a register
   float4 Color;
   float4 Illumination;
   int Shade;
   float LODBias;
   int CubeMap;
   int AlphaIncidenceMap;
   float AlphaIncidenceMaxDist;
   int ColorIncidenceMap;
   float ColorIncidenceMaxDist;
   int GeneratedUV2D;
}

// The incidence maps' coordinates: the angle between the view direction and the normal (1 = facing), and the distance
float2 IncidenceUV(float3 toView, float3 normal, float maxDistance)
{
   const float distance = sqrt(dot(toView, toView));
   return float2(1.0 - (acos(dot(toView / distance, normal)) * 0.636619747), distance / maxDistance);
}

void main(float4 pos : SV_POSITION, float3 normal : OUT_NORMAL, float3 mvNormal : OUT_MV_NORMAL, float3 fragPos : OUT_FRAGPOS, float2 uv : OUT_TEXCOORD,
          float4 vertexColor : OUT_COLOR, float4 fog : OUT_FOG, out float4 o0 : SV_TARGET0, out float4 o1 : SV_TARGET1)
{
   const float3 toView = uViewOrigin - fragPos;
   float4 color;
   if (CubeMap != 0)
   {
      // 1: reflected, 2: with the UV matrix
      const float3 direction = (CubeMap == 1) ? (toView - (normal * (2.0 * dot(toView, normal)))) : toView;
      const float2 coords = (CubeMap == 2) ? ((UVMatrix[0].xy * direction.y) - (UVMatrix[1].xy * direction.x)) : float2(direction.y, -direction.x);
      color = tCubeMap.SampleBias(sampler_tCubeMap, float3(coords.x, -direction.z, coords.y), LODBias);
   }
   else
   {
      color = tBaseTexture.Sample(sampler_tBaseTexture, uv);
   }
   color *= vertexColor;
   if (AlphaIncidenceMap == 1)
   {
      color.a *= tAlphaIncidenceMap.SampleLevel(sampler_tAlphaIncidenceMap, IncidenceUV(toView, normal, AlphaIncidenceMaxDist), 0.0).x;
   }
   if (ColorIncidenceMap == 1)
   {
      color.rgb *= tColorIncidenceMap.SampleLevel(sampler_tColorIncidenceMap, IncidenceUV(toView, normal, ColorIncidenceMaxDist), 0.0).rgb;
   }
   color.rgb = lerp(fog.rgb, color.rgb, fog.a);

#if TONEMAP_TYPE <= 0
   color.rgb = saturate(color.rgb);
#else
   // Gamma encoded, as the canvas it draws onto
   color.rgb = linear_to_gamma(GammaCanvasDisplayMapSDR(gamma_to_linear(max(0.0, color.rgb))));
#endif

   o0 = color;
   o1 = float4(normalize(mvNormal), 1.0);
}
