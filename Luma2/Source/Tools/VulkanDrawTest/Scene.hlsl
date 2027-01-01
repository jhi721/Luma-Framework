// The test's game shaders, compiled to SPIR-V 1.0 by Run.cmd. All blended additively and exact in 16 bit floats.
struct PushConstants
{
   float2 offset;
   float2 scale;
   float4 tint;
};

struct Interpolated
{
   float4 position : SV_Position;
   float2 uv : TEXCOORD0;
};

[[vk::binding(0, 0)]] cbuffer Scene : register(b0) { float4 scene_color; }

[[vk::combinedImageSampler, vk::binding(1, 0)]] Texture2D<float4> scene_image : register(t1);
[[vk::combinedImageSampler, vk::binding(1, 0)]] SamplerState scene_sampler : register(s1);

[[vk::binding(1, 1)]] Texture2D<float4> source : register(t1, space1);
[[vk::binding(2, 1)]] SamplerState source_sampler : register(s2, space1);
[[vk::binding(3, 1), vk::image_format("rgba16f")]] RWTexture2D<float4> output_image : register(u3, space1);
[[vk::push_constant]] PushConstants push;

Interpolated QuadVS([[vk::location(0)]] float2 position : POSITION)
{
   Interpolated output;
   output.position = float4((position * push.scale + push.offset) * 2.0 - 1.0, 0.5, 1.0);
   output.uv = position;
   return output;
}

float4 FirstPS(Interpolated input) : SV_Target0 { return scene_color * push.tint; }

// Mip 1 of the source is 1, and the scene's image its mip 0, which is 0
float4 HookedPS(Interpolated input) : SV_Target0
{
   return scene_color + push.tint * (source.Load(int3(input.uv * 127.0, 1)) + scene_image.SampleLevel(scene_sampler, input.uv, 0));
}

float4 LastPS(Interpolated input) : SV_Target0 { return scene_color * push.tint * 0.5; }

// Replaced by Luma's test
void ReplacedPS(Interpolated input, out float4 first : SV_Target0, out float4 second : SV_Target1)
{
   first = float4(0.25, 0.5, 0.75, 1.0);
   second = float4(1.0, 0.75, 0.5, 0.25);
}

void SubpassPS(Interpolated input, out float4 color : SV_Target0) { color = scene_color + push.tint * 2.0; }

// In each subpass of a pass that keeps its targets from one to the next
void KeptPS(Interpolated input, out float4 color : SV_Target0) { color = scene_color * 0.25 + push.tint * 0.125; }

void SecondaryPS(Interpolated input, out float4 color : SV_Target0) { color = scene_color + push.tint * 4.0; }

// 256 texels over 64 pixels: mip 2, and each mip has its number
float4 SamplePS(Interpolated input) : SV_Target0 { return source.Sample(source_sampler, input.uv); }

// Outside of [0, 1], for the clamps the module patches in: each its own shader
float4 GetUnclamped(Interpolated input) { return float4(input.uv * 2.0, 2.0 - input.uv.x * 2.0, input.uv.x + input.uv.y) - 0.5; }

float4 SaturatePS(Interpolated input) : SV_Target0 { return GetUnclamped(input); }

float4 Unorm8PS(Interpolated input) : SV_Target0 { return GetUnclamped(input); }

float4 BlendInputPS(Interpolated input) : SV_Target0 { return GetUnclamped(input); }

// In its first columns what the format can't hold: infinity, NaN, -infinity and more than its largest value
float4 FloorPS(Interpolated input) : SV_Target0
{
   return input.position.x < 4.0 ? float4(asfloat(0x7F800000), asfloat(0x7FC00000), asfloat(0xFF800000), 70000.0) : GetUnclamped(input);
}

float4 AsyncPS(Interpolated input) : SV_Target0 { return GetUnclamped(input); }

float4 BrokenPS(Interpolated input) : SV_Target0 { return GetUnclamped(input); }

float4 RulePS(Interpolated input) : SV_Target0 { return GetUnclamped(input); }

// Of FrameGenerationTest.cpp: only its call matters
[numthreads(1, 1, 1)] void EmptyCS() {}

[numthreads(8, 8, 1)] void FillCS(uint3 id : SV_DispatchThreadID) {
   const uint2 pixel = id.xy + uint2(push.offset);
   output_image[pixel] += scene_color + push.tint * source.Load(int3(pixel, 0));
}
