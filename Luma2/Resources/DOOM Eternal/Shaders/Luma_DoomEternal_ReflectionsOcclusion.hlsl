// DOOM Eternal, reflections without the game's directional occlusion: a ray already sees what is near. The composite with ray traced reflections (0xE0BE29F7,
// AMD's 0xE222EDBB) multiplies reflections and environment probes by it. So it gets the reflections divided by it, and the probes stay as they were:
// (reflections / occlusion + probes) * occlusion. The outputs replace three of its inputs. Shared with ReflectionsOcclusion.hpp.
// With the blur its last pass does this ("resolve_undimmed_cs").
#include "Includes/Common.hlsl"
#include "Includes/ReflectionsOcclusion.hlsl"

cbuffer CompositeInstance : register(b0)
{
   float4 PositionToViewTexture : packoffset(c0); // UV of a pixel: position * zw
}

Texture2D<float3> OcclusionMap : register(t0); // The mean direction that is occluded, * 0.5 + 0.5. Can be smaller than the scene.
Texture2D<float2> NormalMap : register(t1); // Signed octahedral, in the world
Texture2D<float2> MaskMap : register(t2); // The reflection's weight, and whose it is / 255: 1 the opaque surface's
Texture2D<float4> ReflectionsMap : register(t3); // Times the weight. In alpha the rays' distances.
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);

RWTexture2D<float4> ReflectionsOutput : register(u0);
RWTexture2D<float2> MaskOutput : register(u1);
RWTexture2D<float4> OcclusionOutput : register(u2); // UNORM of 16 bits: the occlusion is steep around 0.5, where a half is coarse

// As the composite reads it
float3 GetNormal(float2 encoded)
{
   float3 normal = float3(encoded, 1.0 - abs(encoded.x) - abs(encoded.y));
   if (normal.z < 0.0)
   {
      normal.xy = (1.0 - abs(encoded.yx)) * float2(encoded.x >= 0.0 ? 1.0 : -1.0, encoded.y >= 0.0 ? 1.0 : -1.0);
   }
   return normalize(normal);
}

[numthreads(8, 8, 1)] void occlusion_cs(uint3 id : SV_DispatchThreadID) {
   const float2 uv = (id.xy + 0.5) * PositionToViewTexture.zw;
   float3 occlusion = RoundOcclusion(OcclusionMap.SampleLevel(LinearSampler, uv, 0.0));
   float2 mask = MaskMap.SampleLevel(PointSampler, uv, 0.0);
   float4 reflections = ReflectionsMap.SampleLevel(LinearSampler, uv, 0.0);
   [branch] if (uint(mask.y * 255.0 + 0.5) == 1)
   {
      UndoOcclusion(GetNormal(NormalMap.Load(int3(id.xy, 0))), reflections.rgb, mask.x, occlusion);
   }
   ReflectionsOutput[id.xy] = reflections;
   MaskOutput[id.xy] = mask;
   OcclusionOutput[id.xy] = float4(occlusion, 1.0);
}
