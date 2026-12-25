// The passes of UpgradeTest.cpp, compiled to SPIR-V 1.0 by Run.cmd
struct PushConstants
{
   float4 color;
   float depth;
};

[[vk::binding(0, 0)]] Texture2D<float4> source : register(t0);
[[vk::binding(1, 0)]] RWStructuredBuffer<float4> texels : register(u1);
[[vk::binding(2, 0)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> storage : register(u2);
[[vk::push_constant]] PushConstants push;

// A triangle over the whole target
float4 FillVS(uint id : SV_VertexID) : SV_Position
{
   return float4(float2((id << 1) & 2, id & 2) * 2.0 - 1.0, push.depth, 1.0);
}

// The half of the target with the lower y, whatever its viewport's height is
float4 TopVS(uint id : SV_VertexID) : SV_Position
{
   return float4(id == 0 ? -5.0 : id == 1 ? 5.0
                                          : 0.0,
      id == 2 ? -5.0 : 0.0, push.depth, 1.0);
}

float4 ColorPS() : SV_Target0
{
   return push.color;
}

void TwoPS(out float4 first : SV_Target0, out float4 second : SV_Target1)
{
   first = push.color;
   second = push.color;
}

float4 SamplePS(float4 position : SV_Position) : SV_Target0
{
   return source.Load(int3(position.xy, 0));
}

// A texel in the middle and the last one
[numthreads(1, 1, 1)] void ReadCS() {
   uint2 size;
   source.GetDimensions(size.x, size.y);
   texels[0] = source.Load(int3(size / 2, 0));
   texels[1] = source.Load(int3(size - 1, 0));
}

   [numthreads(8, 8, 1)] void AddCS(uint2 id : SV_DispatchThreadID)
{
   storage[id] = storage[id] + push.color;
}

// Writes what it draws to the image too
float4 StorePS(float4 position : SV_Position) : SV_Target0
{
   storage[position.xy] = push.color;
   return push.color;
}

[numthreads(8, 8, 1)] void CopyCS(uint2 id : SV_DispatchThreadID) {
   storage[id] = source.Load(int3(id, 0));
}

// The other formats a rule can want, each as a shader declares it
#define DECLARE_SIGNED(name, format)                                                                     \
   [[vk::binding(2, 0)]] [[vk::image_format(format)]] RWTexture2D<float4> storage_##name : register(u2); \
   [numthreads(8, 8, 1)] void name##CS(uint2 id : SV_DispatchThreadID)                                   \
   {                                                                                                     \
      storage_##name[id] = push.color;                                                                   \
   }
DECLARE_SIGNED(R8, "r8snorm");
DECLARE_SIGNED(RG8, "rg8snorm");
DECLARE_SIGNED(R16, "r16snorm");
DECLARE_SIGNED(RG16, "rg16snorm");
