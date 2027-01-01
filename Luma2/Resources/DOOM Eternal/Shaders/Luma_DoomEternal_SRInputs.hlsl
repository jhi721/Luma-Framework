// DOOM Eternal, what Luma draws around an upscaler in place of the game's TAA: "inputs_cs", the motion vectors; "motion_blur_cs", the TAA's second target, that
// the motion blur reads; "mask_cs", the reactive mask; "exposure_cs", the exposure; "output_cs", the upscaler's image into the game's own target;
// "upscale_cs", the scene there without an upscaler; "scene_cs", the scene without negative colors. With a render scale the scene is smaller than the
// game's targets.
#include "Includes/Common.hlsl"

// The game's two constant buffers, one after the other, then Luma's. Shared with TaaInputs.hpp.
cbuffer TaaInputs : register(b0)
{
   float4 ProjectionMatrixZ : packoffset(c0); // Of a depth with near 0 and far 1: the game's own is reversed
   float4 MotionBlurParms : packoffset(c6);
   float2 DepthBias : packoffset(c7); // Of what is nearer than x (the weapon): y
   float4 TexSize : packoffset(c14); // Of the game's targets: size, 1 / size
   float4 ReactiveParams : packoffset(c18); // Scale, threshold, smallest change, whether there's a previous frame's reactivity
   float HasBlurLayers : packoffset(c19.x); // Whether the scene from before and after the depth of field is there
   float2 RenderSize : packoffset(c19.z); // Of the scene, its depth and its velocity
}

Texture2D<float> DepthMap : register(t0); // Near 1, far 0
Texture2D<float2> VelocityMap : register(t1); // Current - previous UV of every pixel, y down, without the jitter
Texture2D<float3> SceneMap : register(t2);
Texture2D<float3> OpaqueMap : register(t3); // The scene before the transparents
Texture2D<float> ExposureMap : register(t4); // The upscaler's
Texture2D<float> PreviousReactivityMap : register(t5);
Texture2D<float2> MotionVectorMap : register(t6); // Previous - current, in pixels
Texture2D<float3> BeforeBlurMap : register(t7); // The scene right before the depth of field, and right after it
Texture2D<float3> AfterBlurMap : register(t8);
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);

// ---- The motion blur's input ----

// At a pixel of the target: near 0, far 1. Nothing is as near as what is outside of the image, as in the game.
float GetDepth(int2 pixel)
{
   const bool isInside = all(pixel >= 0) && all(pixel < int2(TexSize.xy));
   return 1.0 - (isInside ? DepthMap.SampleLevel(PointSampler, (pixel + 0.5) * TexSize.zw, 0.0) : 0.0);
}

// The TAA's second target: 1 / the length of the blur's vector, infinite where nothing moves, and the view depth. With the velocity of the closest of the 4
// diagonal neighbors. By UV, as the game's own pass in front of its DLSS (0x6A55AA44) does with a smaller scene.
float2 GetMotionBlurInput(int2 pixel)
{
   float3 closest = float3(-1.0, -1.0, GetDepth(pixel + int2(-1, -1)));
   const int2 others[3] = {int2(1, -1), int2(-1, 1), int2(1, 1)};
   [unroll] for (uint i = 0; i < 3; i++)
   {
      const float depth = GetDepth(pixel + others[i]);
      closest = depth < closest.z ? float3(others[i], depth) : closest;
   }
   const float2 uv = (pixel + 0.5) * TexSize.zw + closest.xy * TexSize.zw;
   float2 velocity = VelocityMap.SampleLevel(PointSampler, uv, 0.0) * MotionBlurParms.z;
   velocity *= saturate(MotionBlurParms.w * rsqrt(dot(velocity, velocity)));
   const float depth = closest.z + (closest.z < DepthBias.x ? DepthBias.y : 0.0);
   return float2(1.0 / length(velocity * MotionBlurParms.xy), ProjectionMatrixZ.w / (saturate(depth) + ProjectionMatrixZ.z));
}

RWTexture2D<float2> MotionBlurOutput : register(u0);

[numthreads(8, 8, 1)] void motion_blur_cs(uint3 id : SV_DispatchThreadID) {
   MotionBlurOutput[id.xy] = GetMotionBlurInput(id.xy);
}

// ---- The motion vectors ----

// Previous - current, in rendered pixels, y down. Of the pixel's own surface: the upscalers dilate it themselves.
float2 GetMotionVector(int2 pixel)
{
   const float2 motion = -VelocityMap.Load(int3(pixel, 0)) * RenderSize;
   return all(abs(motion) < 65504.0) ? motion : 0.0; // NaN and infinity would spread through an upscaler's history
}

RWTexture2D<float2> MotionVectorOutput : register(u0);

[numthreads(8, 8, 1)] void inputs_cs(uint3 id : SV_DispatchThreadID) {
   MotionVectorOutput[id.xy] = GetMotionVector(id.xy);
}

// ---- The reactive mask ----

// As in AMD's generator: of two exposed and tonemapped scenes, the largest channel's. A negative color is black: the opaque scene isn't cleaned, and at -1
// the curve has a pole.
float GetDifference(float3 a, float3 b)
{
   a = max(0.0, a);
   b = max(0.0, b);
   a *= ExposureMap.Load(int3(0, 0, 0));
   b *= ExposureMap.Load(int3(0, 0, 0));
   return max3(abs(a / (1.0 + a) - b / (1.0 + b)));
}

// What the transparents changed. The depth of field, which also changes the scene, comes between the far and the near ones ("r_dofTransparencySort").
float GetReactivity(uint2 pixel)
{
   const int3 texel = int3(pixel, 0);
   const float3 scene = SceneMap.Load(texel);
   const float3 opaque = OpaqueMap.Load(texel);
   float difference = 0.0;
   [branch] if (HasBlurLayers > 0.0)
   {
      difference = max(GetDifference(BeforeBlurMap.Load(texel), opaque), GetDifference(scene, AfterBlurMap.Load(texel)));
   }
   else
   {
      difference = GetDifference(scene, opaque);
   }
   // The opaque scene doesn't have all of the sky: its clouds are drawn later
   return DepthMap.Load(texel) <= 0.0 ? 0.0 : saturate(difference * ReactiveParams.x);
}

RWTexture2D<float> ReactiveOutput : register(u0);
RWTexture2D<float> ReactivityOutput : register(u1);

// The mask, and the reactivity for the next frame. Only of the transparents that changed where the motion vector comes from: what stays on its surface (glass,
// lamps, holograms) keeps its history, and what left is still in it. Against the 3x3 there, as the jitter moves the edges.
[numthreads(8, 8, 1)] void mask_cs(uint3 id : SV_DispatchThreadID) {
   const uint2 pixel = id.xy;
   const float reactivity = GetReactivity(pixel);
   float strongest = reactivity;
   bool changed = true;
   if (ReactiveParams.w > 0.0)
   {
      const int2 last = int2(RenderSize) - 1;
      const int2 previous = int2(clamp(floor(pixel + 0.5 + MotionVectorMap.Load(int3(pixel, 0))), 0.0, float2(last)));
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
   const float mask = ReactiveParams.y > 0.0 ? (strongest >= ReactiveParams.y ? 0.9 : 0.0) : min(strongest, 0.9);
   ReactiveOutput[pixel] = changed ? mask : 0.0;
   ReactivityOutput[pixel] = reactivity;
}

// ---- The exposure ----

cbuffer ExposureInputs : register(b0)
{
   float4 ToneMapParms; // The post process': x multiplies the scene, w is an exposure in place of the automatic one unless it's 0
}

Texture2D<float> AutoExposure : register(t0); // 2x2, all the same
RWTexture2D<float> ExposureOutput : register(u0);

// What the post process multiplies the scene by, the user's "Exposure" included
[numthreads(1, 1, 1)] void exposure_cs() {
   const float exposure = (ToneMapParms.w != 0.0 ? ToneMapParms.w : AutoExposure.Load(int3(0, 0, 0))) * ToneMapParms.x * LumaSettings.GameSettings.Exposure;
   // Never 0, which the upscalers divide by. NaN becomes 1.
   ExposureOutput[uint2(0, 0)] = exposure >= 0.0 ? clamp(exposure, 1e-5, 65504.0) : 1.0;
}

// ---- The upscaler's image ----

Texture2D<float3> Upscaled : register(t0);
RWTexture2D<float4> SceneOutput : register(u0);

// Linear, with highlights far above 1. Upscalers ring below 0, and a NaN would never leave the bloom, the exposure and the reflections, which read this image in
// the next frame.
float4 GetOutput(float3 color)
{
   return float4(color >= 0.0 ? min(color, 64512.0) : 0.0, 1.0); // The game's own format ended there
}

// RCAS is in the final pass
[numthreads(8, 8, 1)] void output_cs(uint3 id : SV_DispatchThreadID) {
   SceneOutput[id.xy] = GetOutput(Upscaled.Load(int3(id.xy, 0)));
}

// ---- The scene in its place ----

[[vk::image_format("unknown")]] RWTexture2D<float4> SceneInPlace : register(u0);

// What the game's R11G11B10_FLOAT couldn't hold, before the depth of field or an upscaler spreads it: a blend with an alpha above 1 leaves negative
// colors in the 16 bit scene. Only the pixels that need it are written.
[numthreads(8, 8, 1)] void scene_cs(uint3 id : SV_DispatchThreadID) {
   const float3 color = SceneInPlace[id.xy].rgb;
   const float4 clean = GetOutput(color);
   [branch] if (!all(color == clean.rgb)) // NaN too
      SceneInPlace[id.xy] = clean;
}

// ---- Without an upscaler ----

Texture2D<float3> SmallScene : register(t0);

// For a frame that no upscaler draws while the scene is smaller than the target, at whose pixels the game's TAA would read it
[numthreads(8, 8, 1)] void upscale_cs(uint3 id : SV_DispatchThreadID) {
   SceneOutput[id.xy] = GetOutput(SmallScene.SampleLevel(LinearSampler, (id.xy + 0.5) * TexSize.zw, 0.0));
}
