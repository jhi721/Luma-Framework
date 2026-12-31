// Wolfenstein II, "computedeferredcomposite": occlusion and screen space reflections on the opaque scene, then the sky's and the lights'
// scattering. The math is the game's, but for Luma's occlusion, which Main.cpp binds in place of the game's: it has the size of the scene, so it needs
// none of the blur that brings the game's up from half of it, and none of the dither that hides the game's noise from the TAA.
// The hashes are the same shader of the game's sets: NVIDIA, AMD, and NVIDIA with shading rate images.
#include "Includes/Common.hlsl"

cbuffer _viewUniforms_ubo : register(b0, space0)
{
   float4 SsdoParms : packoffset(c0); // x: on, zw: powers of the diffuse and the specular occlusion
   float4 NumMultiSamples : packoffset(c1); // zw: not 0 with a TAA
   float4 FrameNumber : packoffset(c2);
   float4 SsrParms : packoffset(c3); // x: on
   float4 LightScatteringRes : packoffset(c4);
   float4 FogParms : packoffset(c5); // w: the scattering's types, as bits
   float4 LightScatteringParms : packoffset(c6); // y: the volume's far plane
   float4 ProjectionMatrixZ : packoffset(c7);
   float4 GlobalViewOrigin : packoffset(c8);
   float4 FrustumVecTL : packoffset(c9);
   float4 FrustumVecTR : packoffset(c10);
   float4 ResolutionScale : packoffset(c11); // The scale, 1 / the scale
   float4 FrustumVecBL : packoffset(c12);
   float4 FrustumVecBR : packoffset(c13);
   float4 ZNearFar : packoffset(c14); // w: 1 / far
   float4 SkylightingParms : packoffset(c15); // w: the sun disk's scale
   float4 SunLatitude : packoffset(c16);
   float4 SunLongitude : packoffset(c17);
   float4 SunIntensity : packoffset(c18);
   float4 DecoupleSunColorFromSky : packoffset(c19);
   float4 SunColor : packoffset(c20);
}

cbuffer _instanceUniforms_ubo : register(b0, space1)
{
   float4 InstancePositionToViewTexture; // zw: 1 / size
}

GAME_TEXTURE(HalfDepthMap, 0, 1) // 1 - the farthest device depth of each 2x2
SamplerState PointSampler : register(s2, space0);
GAME_TEXTURE(DepthMap, 0, 3)
[[vk::combinedImageSampler]] Texture3D<float4> LightScatteringMap0 : register(t4, space0);
[[vk::combinedImageSampler]] SamplerState LightScatteringMap0_sampler : register(s4, space0);
[[vk::combinedImageSampler]] Texture3D<float4> LightScatteringMap1 : register(t5, space0);
[[vk::combinedImageSampler]] SamplerState LightScatteringMap1_sampler : register(s5, space0);
[[vk::combinedImageSampler]] Texture3D<float4> SkyLightingMap : register(t6, space0);
[[vk::combinedImageSampler]] SamplerState SkyLightingMap_sampler : register(s6, space0);
Texture2D<float4> OcclusionMap : register(t1, space1); // The game's at half the size, or Luma's at the full one
GAME_TEXTURE(SpecularMap, 1, 2)
GAME_TEXTURE(ReflectionMap, 1, 3)
GAME_TEXTURE(ReflectionMaskMap, 1, 4)
[[vk::image_format("unknown")]] RWTexture2D<float4> Target0 : register(u5, space1); // The diffuse light, then all of it
[[vk::image_format("unknown")]] RWTexture2D<float4> Target1 : register(u6, space1);

groupshared float HalfDepth[64];
groupshared float HalfOcclusion[64];

uint GetReversedBits4(uint value)
{
   return reversebits(value) >> 28;
}

float2 GetHammersley(uint count, uint index)
{
   return float2((index + 1) / float(count), GetReversedBits4(index + 1) / 16.0);
}

float GetBayer3x3(uint2 pixel, uint offset)
{
   const uint2 cell = pixel % 3;
   const uint index = (cell.x + cell.y * 3 + offset) % 9;
   return index == 0 ? 0.0 : ((2168608311u >> ((index - 1) << 2)) & 0xF) / 9.0;
}

float FastAtan(float x)
{
   const float magnitude = abs(x);
   const float t = magnitude < 1.0 ? magnitude : 1.0 / magnitude;
   const float t2 = t * t;
   const float angle = (1.0 + (-0.301895 + 0.0872929 * t2) * t2) * t;
   const float positive = magnitude < 1.0 ? angle : PI / 2.0 - angle;
   return x < 0.0 ? -positive : positive;
}

float FastAtan2(float y, float x)
{
   return FastAtan(y / x) + (x < 0.0 ? (y >= 0.0 ? PI : -PI) : 0.0);
}

float3 GetFrustumVector(float2 uv)
{
   const float2 position = uv * ResolutionScale.zw;
   return lerp(lerp(FrustumVecBL.xyz, FrustumVecBR.xyz, position.x), lerp(FrustumVecTL.xyz, FrustumVecTR.xyz, position.x), 1.0 - position.y);
}

// The game's occlusion from the 4x4 around the pixel, by how near their device depths are
float GetGameOcclusion(uint3 localId, float depth)
{
   const uint first = localId.x / 2 + localId.y / 2 * 8;
   float2 sum = 0.0;
   [unroll] for (uint y = 0; y < 4; y++)
   {
      [unroll] for (uint x = 0; x < 4; x++)
      {
         const uint index = first + x + y * 8;
         const float difference = HalfDepth[index] - depth;
         const float weight = exp(-difference * difference * 1000000.0);
         sum += float2(HalfOcclusion[index] * weight, weight);
      }
   }
   return sum.x / sum.y;
}

float3 GetSkyScattering(float2 uv, float depth, float viewDepth)
{
   const float3 direction = GetFrustumVector(uv);
   const float3 view = normalize(direction);
   float3 position;
   position.x = clamp(FastAcos(view.z) / PI, 0.5 / 128.0, 1.0 - 0.5 / 128.0);
   position.y = FastAtan2(view.y, view.x) / (PI * 2.0);
   position.z = clamp(sqrt(viewDepth * ZNearFar.w), 0.5 / 32.0, 1.0 - 0.5 / 32.0);
   float3 scattering = SAMPLE(SkyLightingMap, position).rgb;
   if (SkylightingParms.w > 0.0)
   {
      const float theta = SunLatitude.x * (PI * 0.5);
      const float alpha = SunLongitude.x * PI;
      const float3 sunDirection = float3(sin(theta) * cos(alpha), sin(theta) * sin(alpha), cos(theta));
      const float3 sun = 10.0 * SunIntensity.x * (DecoupleSunColorFromSky.x > 0.0 ? 1.0 : SunColor.rgb);
      scattering += SkylightingParms.w * 10.0 * sun * saturate(pow(saturate(dot(view, sunDirection)), 10000.0) * (depth == 1.0 ? 1.0 : 0.0));
   }
   return scattering;
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID, uint3 localId : SV_GroupThreadID, uint localIndex : SV_GroupIndex) {
   const int3 pixel = int3(id.xy, 0);
   const float2 texelSize = InstancePositionToViewTexture.zw;
   const float2 uv = (id.xy + 0.5) * texelSize;
   const float2 cornerUV = id.xy * texelSize;

   uint2 occlusionSize, depthSize;
   OcclusionMap.GetDimensions(occlusionSize.x, occlusionSize.y);
   DepthMap.GetDimensions(depthSize.x, depthSize.y);
   const bool isLumaOcclusion = all(occlusionSize == depthSize);

   const float2 tapUV = (float2(id.xy - localId.xy) - 2.0 + localId.xy * 2.0) * texelSize;
   [branch] if (!isLumaOcclusion)
   {
      // On the edges between texels, where cards round to different ones: both have to be read as the game does
      HalfDepth[localIndex] = 1.0 - SAMPLE(HalfDepthMap, tapUV).x;
      HalfOcclusion[localIndex] = OcclusionMap.SampleLevel(PointSampler, tapUV, 0.0).x;
   }
   GroupMemoryBarrierWithGroupSync();

   const float depth = DepthMap.Load(pixel).x;
   const float viewDepth = ProjectionMatrixZ.w / (depth + ProjectionMatrixZ.z);
   const bool hasTAA = dot(NumMultiSamples.zw, 1.0) > 0.0;
   float3 color = 0.0;
   if (depth < 1.0)
   {
      float2 occlusion = 1.0; // Diffuse, specular
      if (SsdoParms.x > 0.0)
      {
         occlusion = saturate(pow(max(isLumaOcclusion ? OcclusionMap.Load(pixel).x : GetGameOcclusion(localId, depth), 0.0), SsdoParms.zw));
         if (hasTAA && !isLumaOcclusion)
         {
            const float dither = (GetBayer3x3(id.xy, GetReversedBits4(uint(FrameNumber.x) % 9)) - 0.5) * (50.0 / 255.0);
            occlusion = saturate(occlusion + saturate(occlusion * 2.0) * dither);
         }
      }
      float3 specular = SpecularMap.Load(pixel).rgb;
      if (SsrParms.x > 0.0)
      {
         specular = lerp(specular, SAMPLE(ReflectionMap, uv + texelSize * 0.25).rgb, ReflectionMaskMap.Load(pixel).x);
      }
      color = specular * occlusion.y + Target0[id.xy].rgb * occlusion.x;
   }

   const uint scatteringTypes = asuint(FogParms.w);
   float4 localScattering = 0.0;
   float sunShadow = 1.0;
   if ((scatteringTypes & 6) != 0)
   {
      const uint2 cell = id.xy & 3;
      const float2 jitter = hasTAA ? GetHammersley(16, (cell.x + cell.y * 4 + int(FrameNumber.x)) & 7) * 2.0 - 1.0 : 0.0;
      const float zNear = 0.1;
      const float slice = pow((viewDepth - zNear) / (LightScatteringParms.y - zNear), 0.5) * (LightScatteringRes.z - 1.0) / LightScatteringRes.z;
      const float3 position = float3(cornerUV + (jitter + 0.5) / LightScatteringRes.xy, slice);
      const float2 packed1 = SAMPLE(LightScatteringMap1, position).xy;
      localScattering = float4(SAMPLE(LightScatteringMap0, position).rgb, packed1.x);
      sunShadow = packed1.y;
   }
   if ((scatteringTypes & 2) != 0)
   {
      color += GetSkyScattering(cornerUV, depth, viewDepth) * sunShadow;
   }
   if ((scatteringTypes & 4) != 0)
   {
      color = color * localScattering.w + localScattering.rgb;
   }
   // The range that Core keeps for the game's shader, whose targets are declared as R11G11B10_FLOAT. These aren't.
   color = color >= 0.0 ? min(color, 65024.0) : 0.0; // NaN too
   Target0[id.xy] = float4(color, 1.0);
   Target1[id.xy] = float4(color, 1.0);
}
