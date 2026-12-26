// The dispatches of LateTest.cpp, compiled to SPIR-V 1.0 by Run.cmd: each entry point is a shader of its own to Luma
[[vk::binding(0, 0)]] Texture2D<float4> source : register(t0);
[[vk::binding(2, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> storage : register(u2);
[[vk::binding(3, 0)]] StructuredBuffer<float4> values : register(t3);

#define DECLARE_COPY(name)                                           \
   [numthreads(8, 8, 1)] void name(uint2 id : SV_DispatchThreadID) { \
      storage[id] = source.Load(int3(id, 0));                        \
   }
DECLARE_COPY(PairCS)
DECLARE_COPY(InSecondaryCS)
DECLARE_COPY(HeldCS)

[numthreads(8, 8, 1)] void SwapCS(uint2 id : SV_DispatchThreadID) {
   storage[id] = values[id.x % 4];
}
