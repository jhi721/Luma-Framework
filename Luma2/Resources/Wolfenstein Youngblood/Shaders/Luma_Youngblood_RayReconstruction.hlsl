// Wolfenstein: Youngblood, the guides of DLSS Ray Reconstruction, right before "DeferredCompositeRT_*.hlsl" and from what it reads: what the surfaces do
// to the light. At the scene's size, in the top left of the outputs. "opaque_cs" and "blur_cs", before the TAA: what the presets E and F tell the transparents
// and the depth of field by.
#include "Includes/Common.hlsl"

// The composite's two constant buffers, one after the other: 24 rows and 1
cbuffer CompositeInputs : register(b0)
{
   float4 SsrParms2 : packoffset(c3); // w: the longest hit distance
   float4 SsrParms : packoffset(c4); // y: the smoothness where the reflections begin
   float4 FrustumVecTL : packoffset(c5);
   float4 FrustumVecTR : packoffset(c6);
   float4 ResolutionScale : packoffset(c7); // The scale, 1 / the scale
   float4 FrustumVecBL : packoffset(c8);
   float4 FrustumVecBR : packoffset(c9);
   float4 InstancePositionToViewTexture : packoffset(c24); // zw: 1 / the size of the targets
}

#include "Includes/Reflections.hlsl"

Texture2D<float> DepthMap : register(t0); // Near 0, far 1
Texture2D<float4> SpecularMap : register(t1); // Square root of the specular color, smoothness
Texture2D<float2> NormalMap : register(t2);
Texture2D<float> HitDistanceMap : register(t3); // Square root of the part of the longest one
Texture2D<float3> AlbedoMap : register(t4); // Its square root, from AlbedoPatch.hpp's shaders

RWTexture2D<float4> DiffuseAlbedoOutput : register(u0);
RWTexture2D<float4> SpecularAlbedoOutput : register(u1);
RWTexture2D<float4> NormalsRoughnessOutput : register(u2); // In the world, linear roughness
RWTexture2D<float> HitDistanceOutput : register(u3);

static const float NoHit = 65504.0;

// Below half a step of 8 bits a surface has none: a division by it would bring out what is only noise
float3 CutAlbedo(float3 albedo)
{
   return max3(albedo) < 0.5 / 255.0 ? 0.0 : albedo;
}

[numthreads(8, 8, 1)] void guides_cs(uint3 id : SV_DispatchThreadID) {
   const int3 pixel = int3(id.xy, 0);
   [branch] if (DepthMap.Load(pixel) >= 1.0) // The sky, with NVIDIA's values for it
   {
      DiffuseAlbedoOutput[id.xy] = float4(0.5, 0.5, 0.5, 1.0);
      SpecularAlbedoOutput[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
      NormalsRoughnessOutput[id.xy] = 0.0;
      HitDistanceOutput[id.xy] = NoHit;
      return;
   }
   const float4 encodedSpecular = SpecularMap.Load(pixel);
   const float signedSmoothness = encodedSpecular.a * 2.0 - 1.0; // Not above 0: emissive, never traced
   const float smoothness = sqr(signedSmoothness);
   const float roughness = GetRoughness(smoothness);
   const float3 normal = DecodeNormal(NormalMap.Load(pixel));
   const float3 view = normalize(GetFrustumVector((id.xy + 0.5) * InstancePositionToViewTexture.zw));
   const float encodedDistance = HitDistanceMap.Load(pixel); // 1 without a hit or a ray: the light is image based there
   const float traced = signedSmoothness > 0.0 ? GetTracedPart(smoothness, SsrParms.y) : 0.0;
   const float3 specular = sqr(encodedSpecular.rgb);
   const float3 reflectance = lerp(GetImageReflectance(specular, smoothness, saturate(-dot(view, normal))), GetReflectance(specular, roughness, abs(dot(view, normal))), traced);
   DiffuseAlbedoOutput[id.xy] = float4(CutAlbedo(sqr(AlbedoMap.Load(pixel))), 1.0);
   SpecularAlbedoOutput[id.xy] = float4(CutAlbedo(reflectance), 1.0);
   NormalsRoughnessOutput[id.xy] = float4(normal, roughness);
   // Of the light that there is more of
   HitDistanceOutput[id.xy] = traced >= 0.5 && encodedDistance < 1.0 ? sqr(encodedDistance) * GetMaxHitDistance(smoothness, SsrParms2.w) : NoHit;
}

Texture2D<float4> OpaqueMap : register(t1); // The scene before the transparents
Texture2D<float4> SceneMap : register(t2); // The upscaler's

RWTexture2D<float4> OpaqueOutput : register(u0);

// The sky may be missing from the opaque scene. It has no noise: as if nothing was drawn over it. In the range of the upscaler's color.
[numthreads(8, 8, 1)] void opaque_cs(uint3 id : SV_DispatchThreadID) {
   const int3 pixel = int3(id.xy, 0);
   OpaqueOutput[id.xy] = SanitizeScene(DepthMap.Load(pixel) >= 1.0 ? SceneMap.Load(pixel).rgb : OpaqueMap.Load(pixel).rgb);
}

Texture2D<float3> BlurredMap : register(t0); // The scene after the depth of field
Texture2D<float3> SharpMap : register(t1); // And before it

RWTexture2D<float> BlurOutput : register(u0);

// What the blur added, with NVIDIA's weights. 0 where it's only the rounding of half floats.
[numthreads(8, 8, 1)] void blur_cs(uint3 id : SV_DispatchThreadID) {
   const int3 pixel = int3(id.xy, 0);
   const float3 weights = float3(0.25, 0.5, 0.25);
   const float sharp = dot(SharpMap.Load(pixel), weights);
   const float added = dot(BlurredMap.Load(pixel), weights) - sharp;
   BlurOutput[id.xy] = abs(added) > abs(sharp) / 512.0 ? clamp(added, -65504.0, 65504.0) : 0.0; // NaN too
}
