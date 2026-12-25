Texture2D<float4> source : register(t0); // Zero without one
Texture2D<float4> other : register(t1);
RWTexture2D<float4> output : register(u0);

cbuffer Constants : register(b0) { float4 color; }

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { output[id.xy] = color + source.Load(int3(id.xy, 0)) + other.Load(int3(id.xy, 0)); }
