#include "Includes/Core/Common.hlsl"

Texture2D<float4> source : register(t0);
Texture2D<float4> test_rt : register(t112, LUMA_TEXTURE_SPACE);
SamplerState point_sampler : register(s0);
RWTexture2D<float4> output : register(u0);

cbuffer Constants : register(b0) { float4 color; }

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   output[id.xy] = color + LumaData.CustomData3 + source.SampleLevel(point_sampler, (id.xy + 0.5) / 64.0, 0) + test_rt.Load(int3(id.xy, 0));
}
