// Wolfenstein II, what goes around Core's XeGTAO and GT-VBAO in place of the game's SSDO: their depth, normals and motion from the game's, at half the
// size of the scene, and their result at the scene's size again, with the game's own rules on it.
#include "Includes/Common.hlsl"
#include "Includes/Effects/HalfSizeOcclusion.hlsl"
#include "Includes/Effects/MotionVectorFill.hlsl"

// Shared with AmbientOcclusion.hpp
cbuffer AoInputs : register(b0)
{
   float4 ProjectionMatrixZ;
   float4 WorldToViewX; // View = X * world.x + Y * world.y + Z * world.z, looking down -Z, Y up
   float4 WorldToViewY;
   float4 WorldToViewZ;
   uint2 SceneSize; // In the top left of the game's targets
   float2 VelocityScale; // From its UV of the targets to the scene's, 0 without a velocity
   float4 UvToView; // The scene's UV to view space at a depth of 1: scale, offset
   float MaxDistance; // Where the occlusion has faded out, in meters
}

Texture2D<float4> Source0 : register(t0);
Texture2D<float4> Source1 : register(t1);
Texture2D<float4> Source2 : register(t2);
Texture2D<float4> Source3 : register(t3);
Texture2D<float4> Source4 : register(t4);

float GetViewDepth(float depth)
{
   return ProjectionMatrixZ.w / (depth + ProjectionMatrixZ.z);
}

// In Core's view space: z away from the camera
float3 GetViewNormal(float2 encoded)
{
   const float3 normal = DecodeNormal(encoded);
   const float3 viewNormal = WorldToViewX.xyz * normal.x + WorldToViewY.xyz * normal.y + WorldToViewZ.xyz * normal.z;
   return normalize(float3(viewNormal.xy, -viewNormal.z));
}

// At a depth of 1. "position": in the scene's pixels.
float3 GetRay(float2 position)
{
   return float3(position / SceneSize * UvToView.xy + UvToView.zw, 1.0);
}

RWTexture2D<float> DepthOutput : register(u0);
RWTexture2D<float4> NormalOutput : register(u1);
RWTexture2D<float2> MotionOutput : register(u2); // Previous - current UV, or MOTION_VECTOR_MARKER

// Depth, normals, velocity
[numthreads(8, 8, 1)] void inputs_cs(uint3 id : SV_DispatchThreadID) {
   if (any(id.xy >= (SceneSize + 1) / 2))
      return;
   const uint2 pixel = id.xy * 2;
   const float viewDepth = GetViewDepth(Source0.Load(int3(pixel, 0)).x);
   const float3 normal = GetViewNormal(Source1.Load(int3(pixel, 0)).xy);
   const float2 velocity = Source2.Load(int3(pixel, 0)).xy;
   DepthOutput[id.xy] = GetHalfSizeDepth(viewDepth, normal, GetRay(pixel + 0.5), GetRay(pixel + 1.0));
   NormalOutput[id.xy] = float4(normal, 0.0);
   // The game's is 1 where only the camera moves
   MotionOutput[id.xy] = VelocityScale.x > 0.0 && velocity.x < 1.0 ? -velocity * VelocityScale : MOTION_VECTOR_MARKER;
}

RWTexture2D<float> VisibilityOutput : register(u0);

// Visibility and view depth at half the size, then depth, normals and smoothness (its sign bit is 0 for emissive and other surfaces without
// occlusion). From the 2x2 around the pixel, what is on its plane.
[numthreads(8, 8, 1)] void apply_cs(uint3 id : SV_DispatchThreadID) {
   if (any(id.xy >= SceneSize))
      return;
   const float viewDepth = GetViewDepth(Source2.Load(int3(id.xy, 0)).x);
   const float strength = saturate((MaxDistance - viewDepth) / 5.0) * (Source4.Load(int3(id.xy, 0)).w > 0.5 ? 1.0 : 0.0);
   [branch] if (strength <= 0.0)
   {
      VisibilityOutput[id.xy] = 1.0;
      return;
   }
   const float3 normal = GetViewNormal(Source3.Load(int3(id.xy, 0)).xy);
   const HalfSizeTaps taps = GetHalfSizeTaps(id.xy);
   float visibility = 0.0;
   float weights = 0.0;
   [unroll] for (uint i = 0; i < 4; i++)
   {
      const uint2 offset = uint2(i & 1, i >> 1);
      const uint2 tap = uint2(clamp(taps.First + int2(offset), 0, int2(SceneSize + 1) / 2 - 1));
      const float weight = GetHalfSizeWeight(taps, offset, Source1.Load(int3(tap, 0)).x, GetRay(tap * 2 + 1.0), viewDepth, normal, GetRay(id.xy + 0.5));
      visibility += Source0.Load(int3(tap, 0)).x * weight;
      weights += weight;
   }
   VisibilityOutput[id.xy] = lerp(1.0, saturate(visibility / weights), strength);
}
