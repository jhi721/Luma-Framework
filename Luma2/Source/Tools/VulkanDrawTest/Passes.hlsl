// PassesTest.cpp's own shaders
struct Push
{
   float4 color;
   float depth;
};

[[vk::push_constant]] Push push;

float4 PassesVS(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, push.depth, 1.0); }

float4 PassesPS() : SV_Target0 { return push.color; }

// GetDepth of the app
float PassesDepthPS(float4 position : SV_Position) : SV_Depth { return (floor(position.x) + 0.5) / 16.0; }

// Each sample has a color and a depth of its own (GetSampleColor and GetSampleDepth of the app)
void SamplesPS(float4 position : SV_Position, uint index : SV_SampleIndex, out float4 color : SV_Target0, out float depth : SV_Depth)
{
   const uint x = uint(position.x), y = uint(position.y);
   color = float4((x + index * 3) % 5 == 0 ? 16.0 : index * 0.25, (y + index) % 4 * 0.5, (x + y + index) % 6 == 0 ? -2.0 : 0.125, (x + index * 4) / 64.0);
   depth = ((x * 3 + y * 5 + index * 7) % 16 + 0.5) / 16.0;
}

struct SampleTexel
{
   float4 color;
   float depth;
};

[[vk::binding(0, 0)]] Texture2DMS<float4> sample_colors;
[[vk::binding(1, 0)]] Texture2DMS<float> sample_depths;
[[vk::binding(2, 0)]] RWStructuredBuffer<SampleTexel> sample_texels;

// The samples for the app's CPU
[numthreads(16, 16, 4)] void SamplesCS(uint3 id : SV_DispatchThreadID) {
   const SampleTexel texel = {sample_colors.Load(int2(id.xy), id.z), sample_depths.Load(int2(id.xy), id.z)};
   sample_texels[(id.z * 16 + id.y) * 16 + id.x] = texel;
}
