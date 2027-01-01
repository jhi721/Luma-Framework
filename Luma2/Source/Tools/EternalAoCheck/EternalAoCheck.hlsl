// What Check.py needs around the game's shaders and Luma's. Compiled as Core does for Vulkan.
#include "Includes/Common.hlsl"

cbuffer Check : register(b0)
{
   uint2 Size; // Of the output
   float Weight; // Of what is added
   uint Offset; // 1: at the texels' corners, where the sampler mixes 4 of them
}

SamplerState PointSampler : register(s0);
SamplerState LinearSampler : register(s1);
Texture2D<float4> Source0 : register(t0);
Texture2D<float4> Source1 : register(t1);
Texture2D<float> Source2 : register(t2);

RWTexture2D<float> FactorOutput : register(u0);

// What the game's opaque shaders make of the directional occlusion (0x04B63CD4 and the others), added to the last ones. t1: the world's normals.
[numthreads(8, 8, 1)] void consume_cs(uint3 id : SV_DispatchThreadID) {
   if (any(id.xy >= Size))
      return;
   const float3 normal = Source1.Load(int3(id.xy, 0)).xyz;
   const float occlusion = saturate(dot(Source0.SampleLevel(LinearSampler, (id.xy + (Offset ? 1.0 : 0.5)) / Size, 0.0).xyz * 2.0 - 1.0, normal));
   FactorOutput[id.xy] = Source2.Load(int3(id.xy, 0)) + Weight * sqr(saturate(1.0 - pow(occlusion, 0.7)));
}

RWTexture2D<float4> CopyOutput : register(u0);

// For the formats that GpuRun doesn't read
[numthreads(8, 8, 1)] void copy_cs(uint3 id : SV_DispatchThreadID) {
   CopyOutput[id.xy] = Source0.Load(int3(id.xy, 0));
}
