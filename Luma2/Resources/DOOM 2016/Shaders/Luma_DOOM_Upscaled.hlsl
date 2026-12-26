// DOOM (2016), what follows an upscaler that made a larger image than the game's scene: "upscaled" is its output, sharpened, which the rest of the
// post process reads, and "history" that at the scene's size, in the game's accumulation buffer, where the next frame's reflections and materials
// read this one. "native" is for an image of the scene's size, the game's accumulation buffer gets it too. Each as a pixel and as a compute shader,
// as the game has its TAA.
#include "Includes/Effects/RCAS.hlsl"
#include "Includes/Scene.hlsl"

cbuffer UpscaledInputs : register(b0)
{
   float4 Params; // Of the image that is written: size, then the sharpness and the top of the source's range
}

Texture2D<float4> Source : register(t0);
Texture2D<float2> UnusedMotionVectors : register(t1); // Only read with dynamic sharpening, which is off
SamplerState LinearSampler : register(s0);
RWTexture2D<float4> Target : register(u0);
RWTexture2D<float4> GameTarget : register(u1);

float4 GetUpscaled(int2 pixel)
{
   return SanitizeScene(RCAS(pixel, 0, int2(Params.xy) - 1, Params.z, Source, UnusedMotionVectors, Params.w).rgb);
}

float4 GetHistory(float2 position)
{
   return SanitizeScene(Source.SampleLevel(LinearSampler, position / Params.xy, 0.0).rgb);
}

float4 upscaled_ps(float4 position : SV_Position) : SV_Target0
{
   return GetUpscaled(int2(position.xy));
}

void native_ps(float4 position : SV_Position, out float4 scene : SV_Target0, out float4 gameScene : SV_Target1)
{
   scene = GetUpscaled(int2(position.xy));
   gameScene = scene;
}

float4 history_ps(float4 position : SV_Position) : SV_Target0
{
   return GetHistory(position.xy);
}

[numthreads(8, 8, 1)] void upscaled_cs(uint3 id : SV_DispatchThreadID) {
   if (all(id.xy < uint2(Params.xy)))
      Target[id.xy] = GetUpscaled(id.xy);
}

   // The rest of the game's image stays
   [numthreads(8, 8, 1)] void history_cs(uint3 id : SV_DispatchThreadID)
{
   if (all(id.xy < uint2(Params.xy)))
      Target[id.xy] = GetHistory(id.xy + 0.5);
}

[numthreads(8, 8, 1)] void native_cs(uint3 id : SV_DispatchThreadID) {
   if (any(id.xy >= uint2(Params.xy)))
      return;
   const float4 scene = GetUpscaled(id.xy);
   Target[id.xy] = scene;
   GameTarget[id.xy] = scene;
}
