// The test's passes, compiled to SPIR-V 1.0 by Run.cmd. The values they write are checked by Check.py.
struct SceneConstants
{
   float4 color;
   float4 scale;
   uint frame;
};

struct PushConstants
{
   float4 tint;
};

struct Interpolated
{
   float4 position : SV_Position;
   float2 uv : TEXCOORD0;
};

[[vk::binding(0, 0)]] cbuffer Scene : register(b0) { SceneConstants scene; }

[[vk::binding(1, 0)]] Texture2D<float4> source : register(t1);
[[vk::binding(2, 0)]] SamplerState linear_sampler : register(s2);
[[vk::binding(0, 1)]] RWTexture2D<float4> compute_output : register(u0, space1);
[[vk::push_constant]] PushConstants push;

// A triangle over the whole target, at depth 0.25
Interpolated FullscreenVS(uint id : SV_VertexID)
{
   Interpolated output;
   output.uv = float2((id << 1) & 2, id & 2);
   output.position = float4(output.uv * 2.0 - 1.0, 0.25, 1.0);
   return output;
}

// Writes the constants' color in its left half and twice that in its right one
float4 ScenePS(Interpolated input) : SV_Target0
{
   return scene.color * scene.scale.x * (input.uv.x < 0.5 ? 1.0 : 2.0);
}

// Adds to what ScenePS wrote: the target differs before and after this draw
float4 AddPS(Interpolated input) : SV_Target0
{
   return push.tint;
}

float4 FinalPS(Interpolated input) : SV_Target0
{
   return source.SampleLevel(linear_sampler, input.uv, 0) * push.tint;
}

[numthreads(8, 8, 1)] void FillCS(uint3 id : SV_DispatchThreadID) {
   compute_output[id.xy] = float4(id.x, id.y, 0.5, 1.0);
}
