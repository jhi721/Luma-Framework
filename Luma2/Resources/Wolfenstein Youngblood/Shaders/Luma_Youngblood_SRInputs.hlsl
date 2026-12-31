// Wolfenstein: Youngblood, what Luma draws around an upscaler in place of the game's TAA: "inputs_cs", the motion vectors of the whole screen and the TAA's
// second target, that the motion blur reads; "scene_cs", the scene without negative colors; "mask_cs", the reactive mask, and "outlines_cs" before it;
// "exposure_cs", the exposure; "output_cs", the upscaler's image into the game's own target.
// Below 100% the scene fills only "ResolutionScale" of its targets and of their UV. The motion vectors ("scaled_cs", with the depth) and the mask are
// of the scene's size then, and what the motion blur reads is made for the whole output, as at 100%: "blur_cs" is the TAA's second target, "tiles_cs"
// the map of the largest vectors, which the game makes before its TAA. "history_cs" is the upscaler's image at the scene's size, in the game's
// target, where the next frame's reflections read this one.
#include "Includes/Common.hlsl"

// The game's two constant buffers, one after the other, then Luma's. Shared with TaaInputs.hpp.
cbuffer TaaInputs : register(b0)
{
   float4 ProjectionMatrixZ : packoffset(c0);
   float4 FrustumTopLeft : packoffset(c1); // The view's corners at a depth of 1, without the jitter
   float4 FrustumTopRight : packoffset(c2);
   float4 ResolutionScale : packoffset(c3); // Scale, 1 / scale
   float4 FrustumBottomLeft : packoffset(c4);
   float4 FrustumBottomRight : packoffset(c5);
   float4 ViewOrigin : packoffset(c6);
   float4 PreviousViewProjectionW : packoffset(c7);
   float4 PreviousViewProjectionX : packoffset(c8); // To UV, not to clip space, as the next one
   float4 PreviousViewProjectionY : packoffset(c9);
   float4 MotionBlurParms : packoffset(c17);
   float4 TexSize : packoffset(c18); // Size, 1 / size
   float4 PreviousOrigin : packoffset(c22); // The view's origin through the three rows: W, X and Y
   float4 ReactiveParams : packoffset(c23); // Scale, threshold, smallest change, whether there's a previous frame's reactivity
   float4 PreviousSceneSize : packoffset(c24); // xy: of the previous frame's reactivity, another one with an adaptive scale
}

Texture2D<float> DepthMap : register(t0); // Near 0, far 1
Texture2D<float2> VelocityMap : register(t1); // Current - previous UV of what moves on its own, 1 elsewhere
Texture2D<float3> SceneMap : register(t2);
Texture2D<float3> OpaqueMap : register(t3); // The scene before the transparents
Texture2D<float> ExposureMap : register(t4); // The upscaler's
Texture2D<float> PreviousReactivityMap : register(t5);
Texture2D<float2> MotionVectorMap : register(t6); // Previous - current, in pixels
Texture2D<float> WaterDepthMap : register(t7); // 1 without water, then it can be tiny. The scene fills all of it at any scale.
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);

float GetViewDepth(float depth)
{
   return ProjectionMatrixZ.w / (depth + ProjectionMatrixZ.z);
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
   float2 velocity = GetVelocity(uv, objectVelocity, previous) * ResolutionScale.zw * MotionBlurParms.z;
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
   const float2 pixel = min(floor(position * ResolutionScale.xy), floor(TexSize.xy * ResolutionScale.xy + 0.01) - 2.0);
   const float2 input = GetMotionBlurInput((pixel + 0.5) * TexSize.zw);
   return float2(input.x >= 0.0 ? input.x : asfloat(0x7F800000), input.y); // NaN: nothing moves
}

// Previous - current, in pixels, y down. Of the pixel's own surface: the upscalers dilate it themselves. From the view's origin and not from the
// world's: a level's coordinates leave noise on what is near.
float2 GetMotionVector(uint2 pixel, float2 uv)
{
   const float3 offset = GetRay(uv) * GetViewDepth(DepthMap.Load(int3(pixel, 0)));
   const float3 previous = PreviousOrigin.xyz + float3(dot(offset, PreviousViewProjectionW.xyz), dot(offset, PreviousViewProjectionX.xyz), dot(offset, PreviousViewProjectionY.xyz));
   const float2 objectVelocity = VelocityMap.Load(int3(pixel, 0));
   const float2 motion = -GetVelocity(uv, objectVelocity, previous) * TexSize.xy;
   // None for a point behind the previous camera. A W near 0 overflows the format to infinity, which DLSS spreads through its history.
   return (objectVelocity.x < 1.0 || previous.x > 0.0) && all(abs(motion) < 65504.0) ? motion : 0.0;
}

RWTexture2D<float2> MotionBlurOutput : register(u0);
RWTexture2D<float2> MotionVectorOutput : register(u1);

[numthreads(8, 8, 1)] void inputs_cs(uint3 id : SV_DispatchThreadID) {
   const float2 uv = (id.xy + 0.5) * TexSize.zw;
   MotionBlurOutput[id.xy] = GetMotionBlurInput(uv);
   MotionVectorOutput[id.xy] = GetMotionVector(id.xy, uv);
}

RWTexture2D<float> DepthOutput : register(u0);

// The depth: only of the scene, so that no reader needs to know that the game's image is larger
[numthreads(8, 8, 1)] void scaled_cs(uint3 id : SV_DispatchThreadID) {
   DepthOutput[id.xy] = DepthMap.Load(int3(id.xy, 0));
   MotionVectorOutput[id.xy] = GetMotionVector(id.xy, (id.xy + 0.5) * TexSize.zw);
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
   const float2 blurVector = GetBlurVector(pixel * TexSize.zw, GetViewDepth(DepthMap.Load(int3(pixel, 0))), VelocityMap.Load(int3(pixel, 0)));
   return dot(blurVector, blurVector) < 65504.0 ? blurVector : 0.0; // NaN too
}

float2 GetLonger(float2 a, float2 b)
{
   return dot(a, a) > dot(b, b) ? a : b;
}

RWTexture2D<float2> TilesOutput : register(u0);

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

// ---- The upscaler's input ----

[[vk::image_format("unknown")]] RWTexture2D<float4> SceneInPlace : register(u0);

// What the game's R11G11B10_FLOAT couldn't hold, before the depth of field or an upscaler spreads it: a blend with an alpha above 1 leaves negative
// colors in the 16 bit scene. Only the pixels that need it are written.
[numthreads(8, 8, 1)] void scene_cs(uint3 id : SV_DispatchThreadID) {
   const float3 color = SceneInPlace[id.xy].rgb;
   const float4 clean = SanitizeScene(color);
   [branch] if (!all(color == clean.rgb)) // NaN too
      SceneInPlace[id.xy] = clean;
}

// ---- The reactive mask ----

// The difference that the transparents make, as in AMD's generator: exposed, tonemapped, the largest channel's. Where nothing was drawn the opaque
// scene may not have the sky. A negative color is black: the opaque scene isn't cleaned, and near -1 the curve has a pole.
float GetReactivity(uint2 pixel, float depth)
{
   const float exposure = ExposureMap.Load(int3(0, 0, 0));
   const float3 scene = max(0.0, SceneMap.Load(int3(pixel, 0))) * exposure;
   const float3 opaque = max(0.0, OpaqueMap.Load(int3(pixel, 0))) * exposure;
   const float reactivity = saturate(max3(abs(scene / (1.0 + scene) - opaque / (1.0 + opaque))) * ReactiveParams.x);
   return depth >= 1.0 ? 0.0 : reactivity;
}

RWTexture2D<float> ReactiveOutput : register(u0);
RWTexture2D<float> ReactivityOutput : register(u1);

// The mask, and the reactivity for the next frame. Only of the transparents that changed where the motion vector comes from: what stays on its
// surface (glass, lamps, holograms) keeps its history, and what left is still in it. Against the 3x3 there, as the jitter moves the edges.
[numthreads(8, 8, 1)] void mask_cs(uint3 id : SV_DispatchThreadID) {
   const uint2 pixel = id.xy;
   const float depth = DepthMap.Load(int3(pixel, 0));
   const float reactivity = GetReactivity(pixel, depth);
   float strongest = reactivity;
   bool changed = true;
   if (ReactiveParams.w > 0.0)
   {
      const int2 last = int2(PreviousSceneSize.xy) - 1;
      const float2 sceneSize = floor(TexSize.xy * ResolutionScale.xy + 0.01);
      const int2 previous = int2(clamp(floor((pixel + 0.5 + MotionVectorMap.Load(int3(pixel, 0))) * (PreviousSceneSize.xy / sceneSize)), 0.0, float2(last)));
      strongest = max(reactivity, PreviousReactivityMap.Load(int3(previous, 0)));
      [branch] if (strongest > 0.0 && strongest >= ReactiveParams.y) // Else it isn't in the mask anyway
      {
         float lowest = 1.0;
         float highest = 0.0;
         [unroll] for (int y = -1; y <= 1; y++)
         {
            [unroll] for (int x = -1; x <= 1; x++)
            {
               const float neighbor = PreviousReactivityMap.Load(int3(clamp(previous + int2(x, y), 0, last), 0));
               lowest = min(lowest, neighbor);
               highest = max(highest, neighbor);
            }
         }
         changed = max(max(lowest - reactivity, reactivity - highest), 0.0) >= ReactiveParams.z;
      }
   }
   // Never above 0.9, so that FSR keeps a little history
   float mask = ReactiveParams.y > 0.0 ? (strongest >= ReactiveParams.y ? 0.9 : 0.0) : min(strongest, 0.9);
   mask = changed ? mask : 0.0;
   // The motion vectors are of what is under the water: half, as the game's TAA has it
   const bool isWater = WaterDepthMap.SampleLevel(PointSampler, (pixel + 0.5) * TexSize.zw * ResolutionScale.zw, 0.0) < depth;
   ReactiveOutput[pixel] = isWater ? max(mask, 0.5) : mask;
   ReactivityOutput[pixel] = reactivity;
}

// ---- The outlines, in a frame with depth of field ----

cbuffer OutlinesInputs : register(b0)
{
   float4 ManualExposure; // x: above 0, y is the exposure
   float4 ScenePixel; // zw: 1 / the size of the scene's image
}

Texture2D<float3> Outlines : register(t0); // Black where there are none. Half as large as the scene's image.
Texture2D<float> OutlinesExposure : register(t1); // The game's, 2x2, all the same
[[vk::image_format("unknown")]] RWTexture2D<float4> SceneCopy : register(u0); // From before the depth of field, in the scene's format

// As the game adds them to the scene after its depth of field: the mask's copy of the scene has them too then
[numthreads(8, 8, 1)] void outlines_cs(uint3 id : SV_DispatchThreadID) {
   const float3 outlines = Outlines.SampleLevel(LinearSampler, (id.xy + 0.5) * ScenePixel.zw, 0.0);
   [branch] if (max3(outlines) > 0.0)
   {
      const float exposure = ManualExposure.x > 0.0 ? ManualExposure.y : OutlinesExposure.Load(int3(0, 0, 0));
      SceneCopy[id.xy] = float4(SceneCopy[id.xy].rgb + outlines / exposure, 1.0);
   }
}

// ---- The exposure ----

cbuffer ExposureInputs : register(b0)
{
   float4 SceneMultiplier; // x: the tonemap's constant
}

Texture2D<float> AutoExposure : register(t0); // 2x2, all the same
RWTexture2D<float> ExposureOutput : register(u0);

// What the tonemap multiplies the scene by, the user's "Exposure" included. The bloom next to it isn't one number for the frame.
[numthreads(1, 1, 1)] void exposure_cs() {
   const float exposure = AutoExposure.Load(int3(0, 0, 0)) * SceneMultiplier.x * LumaSettings.GameSettings.Exposure;
   // Never 0, which the upscalers divide by. NaN becomes 1.
   ExposureOutput[uint2(0, 0)] = exposure >= 0.0 ? clamp(exposure, 1e-5, 65504.0) : 1.0;
}

// ---- The upscaler's image ----

Texture2D<float4> Upscaled : register(t0);
RWTexture2D<float4> SceneOutput : register(u0);

// Upscalers ring below 0. RCAS is in the final pass.
[numthreads(8, 8, 1)] void output_cs(uint3 id : SV_DispatchThreadID) {
   SceneOutput[id.xy] = SanitizeScene(Upscaled.Load(int3(id.xy, 0)).rgb);
}

[[vk::image_format("rgba16f")]] RWTexture2D<float4> UpscaledInPlace : register(u0);

// Below 100% the motion blur and "history_cs" read the upscaler's own image
[numthreads(8, 8, 1)] void sanitize_cs(uint3 id : SV_DispatchThreadID) {
   UpscaledInPlace[id.xy] = SanitizeScene(UpscaledInPlace[id.xy].rgb);
}

cbuffer HistoryInputs : register(b0)
{
   float4 SceneSize; // xy
}

// Of an image without NaN. The rest of the game's image stays.
[numthreads(8, 8, 1)] void history_cs(uint3 id : SV_DispatchThreadID) {
   if (all(id.xy < uint2(SceneSize.xy)))
   {
      SceneOutput[id.xy] = SanitizeScene(Upscaled.SampleLevel(LinearSampler, (id.xy + 0.5) / SceneSize.xy, 0.0).rgb);
   }
}
