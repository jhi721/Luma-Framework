// DOOM (2016), what Luma draws in place of the game's TAA before an upscaler: the motion vectors of the whole screen, the TAA's second
// target, that the motion blur reads, and the reactive mask. Each as a pixel and as a compute shader, as the game has its TAA.
// Below 100% the scene fills only "ResolutionScale" of its targets and of their UV. The motion vectors and the mask are of the scene's size then,
// and what the motion blur reads is made for the whole output, as at 100%: "blur" is the TAA's second target, "tiles" the map of the largest
// vectors, which the game makes before its TAA.
#include "Includes/Common.hlsl"

// The game's two constant buffers, one after the other, then Luma's. Shared with TaaInputs.hpp.
cbuffer TaaInputs : register(b0)
{
   float4 TexSize : packoffset(c0); // Size, 1 / size
   float4 PreviousViewProjectionW : packoffset(c1);
   float4 PreviousViewProjectionX : packoffset(c2); // To UV, not to clip space, as the next one
   float4 PreviousViewProjectionY : packoffset(c3);
   float4 RenderPositionToViewTexture : packoffset(c4); // Bias, scale (1 / size)
   float4 MotionBlurParms : packoffset(c13);
   float4 ProjectionMatrixZ : packoffset(c14);
   float4 FrustumTopLeft : packoffset(c15); // The view's corners at a depth of 1, without the jitter
   float4 FrustumTopRight : packoffset(c16);
   float4 ResolutionScale : packoffset(c17); // Scale, 1 / scale
   float4 FrustumBottomLeft : packoffset(c18);
   float4 FrustumBottomRight : packoffset(c19);
   float4 ViewOrigin : packoffset(c20);
   float4 PreviousOrigin : packoffset(c21); // The view's origin through the three rows: W, X and Y
   float4 ReactiveParams : packoffset(c22); // Scale, threshold, smallest change, whether there's a previous frame's reactivity
}

Texture2D<float> DepthMap : register(t0); // Near 0, far 1
Texture2D<float2> VelocityMap : register(t1); // Current - previous UV of what moves on its own, 1 elsewhere
Texture2D<float3> SceneMap : register(t2);
Texture2D<float3> OpaqueMap : register(t3); // The scene before the sky, fog and transparents
Texture2D<float> ExposureMap : register(t4); // The upscaler's
Texture2D<float> PreviousReactivityMap : register(t5);
Texture2D<float2> MotionVectorMap : register(t6); // Previous - current, in pixels
SamplerState PointSampler : register(s1);

float GetViewDepth(float depth)
{
   const float viewDepth = ProjectionMatrixZ.w / (depth + ProjectionMatrixZ.z);
   return viewDepth * (viewDepth < 1.0 ? 10.0 : 1.0); // The first person arms are drawn 10 times nearer
}

// From the view's origin, at a depth of 1
float3 GetRay(float2 uv)
{
   const float2 position = uv * ResolutionScale.zw;
   const float3 top = lerp(FrustumTopLeft.xyz, FrustumTopRight.xyz, position.x);
   const float3 bottom = lerp(FrustumBottomLeft.xyz, FrustumBottomRight.xyz, position.x);
   return lerp(bottom, top, 1.0 - position.y);
}

// In the order of the game's operations: at the world's coordinates another one gives other results
float ProjectToPrevious(float3 world, float4 row)
{
   return world.x * row.x + (world.y * row.y + (world.z * row.z + row.w));
}

// Current - previous UV, of the object if it moves on its own, else of the camera. "previous": W, X and Y in the previous frame.
float2 GetVelocity(float2 uv, float2 objectVelocity, float3 previous)
{
   return objectVelocity.x < 1.0 ? objectVelocity : uv - previous.yz * (1.0 / previous.x) * ResolutionScale.xy;
}

// How far the motion blur goes, in the output's UV. The game's math, whose limit is in the output's pixels.
float2 GetBlurVector(float2 uv, float viewDepth, float2 objectVelocity)
{
   const float3 world = ViewOrigin.xyz + GetRay(uv) * viewDepth;
   const float3 previous = float3(ProjectToPrevious(world, PreviousViewProjectionW), ProjectToPrevious(world, PreviousViewProjectionX), ProjectToPrevious(world, PreviousViewProjectionY));
   float2 velocity = GetVelocity(uv, objectVelocity, previous) * ResolutionScale.zw;
   velocity *= MotionBlurParms.z;
   velocity *= saturate(MotionBlurParms.w * rsqrt(dot(velocity, velocity)));
   return velocity * MotionBlurParms.xy;
}

// The TAA's second target: 1 / the length of the blur's vector, infinite where nothing moves, and the view depth. With the game's velocity of
// the closest of the 4 diagonal neighbors.
float2 GetMotionBlurInput(float2 uv)
{
   const float4 depths = DepthMap.GatherRed(PointSampler, uv, int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1));
   float3 closest = float3(-1.0, -1.0, depths.x);
   closest = depths.y < closest.z ? float3(1.0, -1.0, depths.y) : closest;
   closest = depths.z < closest.z ? float3(-1.0, 1.0, depths.z) : closest;
   closest = depths.w < closest.z ? float3(1.0, 1.0, depths.w) : closest;
   uv += closest.xy * TexSize.zw;
   const float viewDepth = GetViewDepth(closest.z);
   return float2(1.0 / length(GetBlurVector(uv, viewDepth, VelocityMap.SampleLevel(PointSampler, uv, 0.0))), viewDepth);
}

// The same for a pixel of the whole output, of the scene's pixel there. No neighbor is outside the scene.
float2 GetFullMotionBlurInput(float2 position)
{
   const float2 pixel = min(floor(position * ResolutionScale.xy), floor(TexSize.xy * ResolutionScale.xy) - 2.0);
   const float2 input = GetMotionBlurInput((pixel + 0.5) * TexSize.zw);
   return float2(input.x >= 0.0 ? input.x : asfloat(0x7F800000), input.y); // NaN: nothing moves
}

// Previous - current, in pixels, y down. Of the pixel's own surface: the upscalers dilate it themselves. From the view's origin and not from the
// world's: a level's coordinates leave a float half a pixel of noise on what is near.
float2 GetMotionVector(uint2 pixel, float2 uv)
{
   const float3 offset = GetRay(uv) * GetViewDepth(DepthMap.Load(int3(pixel, 0)));
   const float3 previous = PreviousOrigin.xyz + float3(dot(offset, PreviousViewProjectionW.xyz), dot(offset, PreviousViewProjectionX.xyz), dot(offset, PreviousViewProjectionY.xyz));
   const float2 objectVelocity = VelocityMap.Load(int3(pixel, 0));
   const float2 motion = -GetVelocity(uv, objectVelocity, previous) * TexSize.xy;
   // None for a point behind the previous camera. A W near 0 overflows the format to infinity, which DLSS spreads through its history.
   return (objectVelocity.x < 1.0 || previous.x > 0.0) && all(abs(motion) < 65504.0) ? motion : 0.0;
}

// The difference that the transparents make, as in AMD's generator: exposed, tonemapped, the largest channel's. The sky isn't in the opaque
// scene, so where nothing else is there's no way to tell it from smoke.
float GetReactivity(uint2 pixel)
{
   const float exposure = ExposureMap.Load(int3(0, 0, 0));
   // Below 0 the curve has a pole
   const float3 scene = max(0.0, SceneMap.Load(int3(pixel, 0))) * exposure;
   const float3 opaque = max(0.0, OpaqueMap.Load(int3(pixel, 0))) * exposure;
   const float reactivity = saturate(max3(abs(scene / (1.0 + scene) - opaque / (1.0 + opaque))) * ReactiveParams.x);
   return DepthMap.Load(int3(pixel, 0)) >= 1.0 ? 0.0 : reactivity;
}

// The mask, and the reactivity for the next frame. Only of the transparents that changed where the motion vector comes from: what stays on its
// surface (glass, lamps, holograms) keeps its history, and what left is still in it. Against the 3x3 there, as the jitter moves the edges.
void GetMask(uint2 pixel, out float mask, out float reactivity)
{
   reactivity = GetReactivity(pixel);
   float strongest = reactivity;
   bool changed = true;
   if (ReactiveParams.w > 0.0)
   {
      const float2 last = floor(TexSize.xy * ResolutionScale.xy + 0.01) - 1.0;
      const int2 previous = int2(clamp(floor(pixel + 0.5 + MotionVectorMap.Load(int3(pixel, 0))), 0.0, last));
      strongest = max(reactivity, PreviousReactivityMap.Load(int3(previous, 0)));
      [branch] if (strongest > 0.0 && strongest >= ReactiveParams.y) // Else it isn't in the mask anyway
      {
         float lowest = 1.0;
         float highest = 0.0;
         [unroll] for (int y = -1; y <= 1; y++)
         {
            [unroll] for (int x = -1; x <= 1; x++)
            {
               const float neighbor = PreviousReactivityMap.Load(int3(clamp(previous + int2(x, y), 0, int2(last)), 0));
               lowest = min(lowest, neighbor);
               highest = max(highest, neighbor);
            }
         }
         changed = max(max(lowest - reactivity, reactivity - highest), 0.0) >= ReactiveParams.z;
      }
   }
   // Never above 0.9, so that FSR keeps a little history
   mask = ReactiveParams.y > 0.0 ? (strongest >= ReactiveParams.y ? 0.9 : 0.0) : min(strongest, 0.9);
   mask = changed ? mask : 0.0;
}

float2 GetUV(float2 position)
{
   return position * RenderPositionToViewTexture.zw + RenderPositionToViewTexture.xy;
}

void inputs_ps(float4 position : SV_Position, out float2 motionBlurInput : SV_Target0, out float2 motionVector : SV_Target1)
{
   const float2 uv = GetUV(position.xy);
   motionBlurInput = GetMotionBlurInput(uv);
   motionVector = GetMotionVector(uint2(position.xy), uv);
}

void mask_ps(float4 position : SV_Position, out float mask : SV_Target0, out float reactivity : SV_Target1)
{
   GetMask(uint2(position.xy), mask, reactivity);
}

RWTexture2D<float2> MotionBlurOutput : register(u0);
RWTexture2D<float2> MotionVectorOutput : register(u1);
RWTexture2D<float> ReactiveOutput : register(u2);
RWTexture2D<float> ReactivityOutput : register(u5);

[numthreads(8, 8, 1)] void inputs_cs(uint3 id : SV_DispatchThreadID) {
   const float2 uv = GetUV(id.xy + 0.5);
   MotionBlurOutput[id.xy] = GetMotionBlurInput(uv);
   MotionVectorOutput[id.xy] = GetMotionVector(id.xy, uv);
}

   [numthreads(8, 8, 1)] void mask_cs(uint3 id : SV_DispatchThreadID)
{
   float mask, reactivity;
   GetMask(id.xy, mask, reactivity);
   ReactiveOutput[id.xy] = mask;
   ReactivityOutput[id.xy] = reactivity;
}

// ---- Below 100% ----

// The depth: only of the scene, so that no reader needs to know that the game's image is larger
void scaled_ps(float4 position : SV_Position, out float2 motionVector : SV_Target0, out float depth : SV_Target1)
{
   motionVector = GetMotionVector(uint2(position.xy), GetUV(position.xy));
   depth = DepthMap.Load(int3(position.xy, 0));
}

float2 blur_ps(float4 position : SV_Position) : SV_Target0
{
   return GetFullMotionBlurInput(position.xy);
}

RWTexture2D<float> DepthOutput : register(u3);
RWTexture2D<float2> TilesOutput : register(u4);

[numthreads(8, 8, 1)] void scaled_cs(uint3 id : SV_DispatchThreadID) {
   MotionVectorOutput[id.xy] = GetMotionVector(id.xy, GetUV(id.xy + 0.5));
   DepthOutput[id.xy] = DepthMap.Load(int3(id.xy, 0));
}

   [numthreads(8, 8, 1)] void blur_cs(uint3 id : SV_DispatchThreadID)
{
   MotionBlurOutput[id.xy] = GetFullMotionBlurInput(id.xy + 0.5);
}

// The game's pattern: 2x2 of every 4x4 pixels of the output, for each tile of 64x64
#define TILE_SAMPLES 16
groupshared float2 TileVectors[TILE_SAMPLES * TILE_SAMPLES];

float2 GetTileVector(uint2 position)
{
   if (any(position >= uint2(TexSize.xy)))
      return 0.0;
   const int2 pixel = int2((position + 0.5) * ResolutionScale.xy);
   const float2 blurVector = GetBlurVector(GetUV(pixel), GetViewDepth(DepthMap.Load(int3(pixel, 0))), VelocityMap.Load(int3(pixel, 0)));
   return dot(blurVector, blurVector) < 65504.0 ? blurVector : 0.0; // NaN too
}

float2 GetLonger(float2 a, float2 b)
{
   return dot(a, a) > dot(b, b) ? a : b;
}

[numthreads(TILE_SAMPLES, TILE_SAMPLES, 1)] void tiles_cs(uint3 id : SV_DispatchThreadID, uint3 tile : SV_GroupID, uint3 local : SV_GroupThreadID) {
   const uint2 position = id.xy * 4;
   const uint row = local.y * TILE_SAMPLES;
   float2 longest = GetLonger(GetTileVector(position), GetTileVector(position + uint2(1, 0)));
   longest = GetLonger(longest, GetTileVector(position + uint2(0, 1)));
   longest = GetLonger(longest, GetTileVector(position + uint2(1, 1)));
   TileVectors[row + local.x] = longest;
   GroupMemoryBarrierWithGroupSync();
   if (local.x == 0)
   {
      longest = TileVectors[row];
      [unroll] for (uint x = 1; x < TILE_SAMPLES; x++)
         longest = GetLonger(longest, TileVectors[row + x]);
      TileVectors[row] = longest;
   }
   GroupMemoryBarrierWithGroupSync();
   if (local.x == 0 && local.y == 0)
   {
      longest = TileVectors[0];
      [unroll] for (uint y = 1; y < TILE_SAMPLES; y++)
         longest = GetLonger(longest, TileVectors[y * TILE_SAMPLES]);
      TilesOutput[tile.xy] = longest;
   }
}
