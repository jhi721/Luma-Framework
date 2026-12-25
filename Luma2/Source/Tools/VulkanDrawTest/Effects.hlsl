// EffectsTest's game shaders, compiled to SPIR-V 1.0 by Run.py. Each call has a scale of its own.
struct PushConstants
{
   float scale;
   uint offset;
};

[[vk::binding(0, 0)]] Texture2D<float4> source;
[[vk::binding(6, 0), vk::image_format("r8")]] RWTexture2D<float> ao;
[[vk::push_constant]] PushConstants push;

float4 EffectVS(uint id : SV_VertexID) : SV_Position { return float4(float2((id << 1) & 2, id & 2) * 2.0 - 1.0, 0.5, 1.0); }

float4 EffectPS(float4 position : SV_Position) : SV_Target0 { return source.Load(int3(position.xy, 0)) * push.scale; }

[numthreads(8, 8, 1)] void EffectCS(uint3 id : SV_DispatchThreadID) { ao[id.xy + push.offset] = push.scale; }
