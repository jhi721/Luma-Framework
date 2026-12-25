// The passes of PassesTest.cpp's module (Passes.cpp)

cbuffer Constants : register(b0)
{
   float4 color;
   float depth;
}

struct Item
{
   float4 color;
   uint4 number;
};

Texture2D<float4> source : register(t0);
StructuredBuffer<Item> items : register(t1);
ByteAddressBuffer raw : register(t2);
Buffer<float4> texels : register(t3);
Buffer<uint> numbers : register(t4);
RWStructuredBuffer<uint> written_items : register(u1);
RWByteAddressBuffer written_raw : register(u2);
RWBuffer<float4> written_texels : register(u3);
RWTexture2D<float4> written_image : register(u4);
SamplerState first_sampler : register(s0);
SamplerState second_sampler : register(s1);
SamplerState third_sampler : register(s2);

float4 depth_vs(uint id : SV_VertexID) : SV_Position { return float4(id & 1 ? 1.0 : -1.0, id & 2 ? -1.0 : 1.0, depth, 1.0); }

float4 writing_vs(uint id : SV_VertexID) : SV_Position
{
   written_items[id] = id;
   return 0.0;
}

float4 color_ps() : SV_Target0 { return color; }

void nothing_ps() {}

float gradient_ps(float4 position : SV_Position) : SV_Depth { return 1.0 - position.x / 16.0; }

float4 read_ps(float4 position : SV_Position) : SV_Target0 { return source.Load(int3(position.xy, 0)); }

float4 UseBuffers(uint2 pixel)
{
   const uint i = pixel.y * 16 + pixel.x;
   uint item_count, stride, texel_count;
   items.GetDimensions(item_count, stride);
   texels.GetDimensions(texel_count);
   const float4 result = float4(items[i].color.x, raw.Load(i * 4) / 256.0, texels[i].x, numbers[i] / 256.0);
   written_items[i] = items[i].number.x * 2 + item_count;
   written_raw.Store(i * 4, numbers[i] + texel_count);
   written_texels[i] = texels[i] * 2.0;
   written_image[pixel] = result * 0.5;
   return result;
}

float4 buffers_ps(float4 position : SV_Position) : SV_Target0 { return UseBuffers(uint2(position.xy)); }

[numthreads(4, 4, 1)] void buffers_cs(uint3 id : SV_DispatchThreadID) { UseBuffers(id.xy); }

// From -1 to 2
float4 UseSamplers(float x)
{
   const float2 uv = float2(x / 16.0 * 3.0 - 1.0, 0.5);
   return float4(source.SampleLevel(first_sampler, uv, 0).x, source.SampleLevel(second_sampler, uv, 0).x, source.SampleLevel(third_sampler, uv, 0).x, 1.0);
}

float4 samplers_ps(float4 position : SV_Position) : SV_Target0 { return UseSamplers(position.x); }

[numthreads(4, 4, 1)] void samplers_cs(uint3 id : SV_DispatchThreadID) { written_image[id.xy] = UseSamplers(id.x + 0.5); }
