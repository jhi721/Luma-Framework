// The test's game shaders, compiled to SPIR-V 1.0 by Run.py: the scene is in Surface.hlsl

#include "Surface.hlsl"

struct PushConstants
{
   float2 size; // Of the target
   float2 jitter; // Of the samples, in its pixels
   float time; // Frames
   float cut; // Another scene when it isn't 0
   float brightness;
   float unused;
   float4 marker;
};

[[vk::push_constant]] PushConstants push;
[[vk::binding(0, 0)]] Texture2D<float4> source : register(t0);
[[vk::binding(1, 0)]] SamplerState source_sampler : register(s1);

float4 FullscreenVS(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.5, 1.0); }

void ScenePS(float4 position : SV_Position, out float4 color : SV_Target0, out float2 motion : SV_Target1, out float depth : SV_Depth)
{
   const Surface surface = GetSurface((position.xy + push.jitter) / push.size, push.time, push.cut);
   color = float4(surface.color * push.brightness, 1.0);
   motion = -surface.velocity; // To where it was
   depth = surface.depth;
}

// What an upscaler should come to
float4 ReferencePS(float4 position : SV_Position) : SV_Target0
{
   float3 color = 0.0;
   for (int i = 0; i < 64; i++)
      color += GetSurface((floor(position.xy) + (float2(i % 8, i / 8) + 0.5) / 8.0) / push.size, push.time, push.cut).color;
   return float4(color / 64.0, 1.0);
}

float4 TaaPS(float4 position : SV_Position) : SV_Target0 { return source.SampleLevel(source_sampler, position.xy / push.size, 0.0); }

// Drawn after the TAA in its pass, with the state set before it
float4 MarkerPS(float4 position : SV_Position) : SV_Target0 { return push.marker + source.Load(int3(0, 0, 0)).a; }

// The same two as dispatches
[[vk::binding(2, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> output : register(u2);

[numthreads(8, 8, 1)] void TaaCS(uint3 id : SV_DispatchThreadID) {
   if (all(id.xy < uint2(push.size)))
      output[id.xy] = source.SampleLevel(source_sampler, (id.xy + 0.5) / push.size, 0.0);
}

   [numthreads(8, 8, 1)] void MarkerCS(uint3 id : SV_DispatchThreadID)
{
   output[id.xy] = push.marker + source.Load(int3(0, 0, 0)).a;
}
