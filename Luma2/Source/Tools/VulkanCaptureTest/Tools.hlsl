// The passes of VulkanToolsTest.cpp, compiled to SPIR-V by Run.cmd. The values they write are checked by ToolsCheck.py.
struct PushConstants
{
   float4 tint;
};

[[vk::binding(0, 0)]] cbuffer Constants : register(b0) { float4 color; }

[[vk::binding(1, 0)]] Texture2DMS<float4> multisampled : register(t1);
[[vk::binding(1, 0)]] Texture2D<float> depth : register(t1);
[[vk::binding(1, 0)]] Texture2D<float4> sampled : register(t1);
[[vk::binding(2, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> image_output : register(u2);
[[vk::binding(3, 0)]] StructuredBuffer<float4> buffer_input : register(t3);
[[vk::binding(4, 0)]] RWStructuredBuffer<float4> buffer_output : register(u4);
[[vk::binding(5, 0)]] Buffer<float4> texels : register(t5);
[[vk::binding(6, 0)]] [[vk::image_format("rgba32f")]] RWBuffer<float4> texel_output : register(u6);
#ifdef SUBPASS_INPUT // Its presence alone makes a shader need a render pass
[[vk::input_attachment_index(0)]] [[vk::binding(7, 0)]] SubpassInput<float4> first_subpass;
#endif
[[vk::push_constant]] PushConstants push;

// A triangle over the whole target, at depth 0.25
float4 FullscreenVS(uint id : SV_VertexID) : SV_Position
{
   return float4(float2((id << 1) & 2, id & 2) * 2.0 - 1.0, 0.25, 1.0);
}

// Each sample has another red: 1.5 on average
float4 MsaaPS(uint sample_index : SV_SampleIndex) : SV_Target0
{
   return float4(sample_index, 0.5, 0.25, 1.0);
}

float4 SubFirstPS() : SV_Target0 { return float4(0.25, 0.0, 0.0, 1.0); }
#ifdef SUBPASS_INPUT
float4 SubSecondPS() : SV_Target0 { return first_subpass.SubpassLoad() * 2.0; }
#endif
float4 LostPS() : SV_Target0 { return float4(0.375, 0.0, 0.0, 1.0); }

float4 ResolvedPS() : SV_Target0 { return float4(0.625, 0.0, 0.0, 1.0); }

float4 ExtendedPS() : SV_Target0 { return float4(0.875, 0.0, 0.0, 1.0); }

float4 PresentPS() : SV_Target0 { return push.tint; }

float4 SecondaryFirstPS(float4 position : SV_Position) : SV_Target0
{
   return multisampled.Load(int2(position.xy), 2).x * color;
}

float4 SecondaryLastPS() : SV_Target0 { return float4(0.25, 0.0, 0.0, 0.0); }

[numthreads(8, 8, 1)] void SecondaryCS(uint3 id : SV_DispatchThreadID) { image_output[id.xy] = float4(id.xy, 1.0, 1.0); }

float4 QueryPS() : SV_Target0
{
   return float4(0.125, 0.0, 0.0, 1.0);
}

float4 QueriedFirstPS() : SV_Target0 { return float4(0.25, 0.0, 0.0, 1.0); }

float4 QueriedLastPS() : SV_Target0 { return float4(0.5, 0.0, 0.0, 0.0); }

[numthreads(8, 1, 1)] void BufferCS(uint3 id : SV_DispatchThreadID) {
   buffer_output[id.x] = buffer_input[id.x] * 2.0;
   texel_output[id.x] = texels[id.x] + 1.0;
}

float4 SuspendedPS() : SV_Target0
{
   return float4(0.75, 0.0, 0.0, 1.0);
}

uint4 IntegerPS() : SV_Target0 { return 7; }

int4 SignedPS() : SV_Target0 { return int4(-51, 102, -3, 1); }

uint4 IntegerMsaaPS(uint sample_index : SV_SampleIndex) : SV_Target0 { return 51 + sample_index * 40; }

float4 StencilPS() : SV_Target0 { return float4(0.0, 1.0, 0.0, 1.0); }

float4 ObjectPS() : SV_Target0 { return float4(3.0, 0.0, 0.0, 1.0); }

// Has a read through an address, which never runs: HLSL has no words for it
[numthreads(8, 8, 1)] void ObjectCS(uint3 id : SV_DispatchThreadID) { image_output[id.xy] = id.x > 4096 ? vk::RawBufferLoad<float>(8) : float4(id.xy, 2.0, 1.0); }
   [numthreads(8, 8, 1)] void GeneratedCS(uint3 id : SV_DispatchThreadID) { image_output[id.xy] = float4(id.xy, 3.0, 1.0); }

[numthreads(8, 8, 1)] void PickedCS(uint3 id : SV_DispatchThreadID) { image_output[id.xy] = float4(id.xy, 5.0, 1.0); }
   [numthreads(8, 8, 1)] void DepthCS(uint3 id : SV_DispatchThreadID) { image_output[id.xy] = float4(depth.Load(int3(id.xy, 0)), 0.0, 0.0, 1.0); }

[shader("raygeneration")] void RayGen() { image_output[DispatchRaysIndex().xy] = float4(DispatchRaysIndex().xy, 4.0, 1.0); }

// Each kind of input in a channel of its own: a cbuffer at a dynamic offset, a texture, a buffer and the push constants
float4 GetInputs(uint2 pixel)
{
   return float4(color.x, sampled.Load(int3(pixel, 0)).x, buffer_input[0].x, push.tint.x);
}

float4 InputsPS(float4 position : SV_Position) : SV_Target0 { return GetInputs(uint2(position.xy)); }

[numthreads(8, 8, 1)] void InputsCS(uint3 id : SV_DispatchThreadID) { image_output[id.xy] = GetInputs(id.xy); }

// With a pushed descriptor, and with one of a set that can be updated after it's bound
float4 PushedPS(float4 position : SV_Position) : SV_Target0
{
   return sampled.Load(int3(position.xy, 0));
}

float4 LatePS(float4 position : SV_Position) : SV_Target0 { return sampled.Load(int3(position.xy, 0)) + 1.0; }
