// VariantsTest.cpp's shaders, compiled to SPIR-V by Run.py. Each of the game's writes a number of its own, and Luma's in its place 2.
#if defined(LIBRARY_Both)
// Two stages in one module
[shader("vertex")] float4 BothVS(uint id : SV_VertexID, out float value : VALUE) : SV_Position
{
   value = 1.0;
   return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.5, 1.0);
}

[shader("pixel")] uint BothPS(float value : VALUE) : SV_Target0 { return uint(value); }
#elif defined(LIBRARY_HeapRays)
struct RaysPush
{
   uint64_t target;
   uint2 unused;
   uint4 others[14];
   uint4 last; // Where Luma's addresses go
};

[[vk::push_constant]] RaysPush push;

[shader("raygeneration")] void HeapRays() {
   vk::RawBufferStore<uint4>(push.target + 16, push.last);
   vk::RawBufferStore<uint2>(push.target + 32, push.others[13].zw); // The indices of Luma's descriptors
}
#elif defined(LAST_PAIRS)
// Up to where Luma's push data begins with 256 bytes of it (1), and 8 bytes past that (2)
struct LongPush
{
   uint64_t target;
   uint2 unused;
   uint4 others[13];
   uint2 last[LAST_PAIRS];
};

[[vk::push_constant]] LongPush push;

[numthreads(1, 1, 1)] void HeapFullCS() { vk::RawBufferStore<uint>(push.target, push.last[0].x == 7 ? 1 : 0); }

[numthreads(1, 1, 1)] void HeapOverCS() { vk::RawBufferStore<uint>(push.target, push.last[LAST_PAIRS - 1].x == 7 ? 1 : 0); }
#else
struct HeapPush
{
   uint64_t target;
};

[[vk::push_constant]] HeapPush push;

[numthreads(1, 1, 1)] void HeapCS() { vk::RawBufferStore<uint>(push.target, 1); }

   [numthreads(1, 1, 1)] void HeapPlainCS()
{}


[[vk::binding(0, 0)]] RWStructuredBuffer<uint> result : register(u0);

[numthreads(1, 1, 1)] void ReplacedCS() { result[0] = 1; }

   [numthreads(1, 1, 1)] void SharedCS()
{
   result[0] = 9;
}

[numthreads(1, 1, 1)] void PlainCS() { result[0] = 3; }

   // Main.cpp's module gives those with the names of the next two in place of them
   [numthreads(1, 1, 1)] void PatchCS()
{
   result[0] = 5;
}

[numthreads(1, 1, 1)] void UnknownCS() { result[0] = 7; }

   // Luma's read its textures and static samplers
   [numthreads(1, 1, 1)] void TexturesCS()
{
   result[0] = 8;
}

[numthreads(1, 1, 1)] void HeapTexturesCS() { vk::RawBufferStore<uint>(push.target, 8); }

[[vk::binding(13, 7)]] cbuffer LumaSettings : register(b13, space7)
{
   float4 settings[3];
} // Up to the paper whites

[[vk::binding(112, 7)]] Texture2D<uint> nothing_of_lumas : register(t112, space7);

[numthreads(1, 1, 1)] void PatchedPatchCS() { result[0] = settings[2].z > 0.0 ? 2 : 0; }

   [numthreads(1, 1, 1)] void PatchedUnknownCS()
{
   result[0] = nothing_of_lumas[uint2(0, 0)];
}

float4 TriangleVS(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.5, 1.0); }

uint LibraryPS() : SV_Target0 { return 4; }

uint TexturesPS() : SV_Target0 { return 8; }

uint PlainPS() : SV_Target0 { return 3; }

// Triangles that are only there with what the game bound
[[vk::binding(0, 0)]] cbuffer Placement : register(b1)
{
   float scale;
}

float4 PlacedVS(uint id : SV_VertexID) : SV_Position { return float4(TriangleVS(id).xy * scale, 0.5, 1.0); }

float4 PushedVS(uint id : SV_VertexID) : SV_Position { return float4(TriangleVS(id).xy * asfloat(uint(push.target)), 0.5, 1.0); }

float BlendedPS() : SV_Target0 { return 4.0; }

// In place of VariantsGame.frag, which only the checks read
[[vk::binding(0, 0)]] StructuredBuffer<uint> written : register(t0);
[[vk::binding(1, 0)]] RWStructuredBuffer<uint> only_read : register(u1);
[[vk::binding(2, 0)]] RWTexture2D<float4> image : register(u2);
[[vk::binding(3, 0)]] StructuredBuffer<uint> missing : register(t3);

float4 FittingPS([[vk::location(2)]] float4 second : A, [[vk::location(5)]] float3 turned : B, [[vk::location(6)]] float4 last : C, [[vk::location(9)]] float4 wide : D) : SV_Target1
{
   return second + float4(turned, 0.0) + last + wide + written[0];
}

float4 OtherInputPS([[vk::location(7)]] float4 unused : A) : SV_Target1 { return unused; }

float4 WritingPS() : SV_Target1
{
   only_read[0] = 1;
   return 0.0;
}

float4 ImagePS() : SV_Target1 { return image[uint2(0, 0)]; }

float4 MissingPS() : SV_Target1 { return missing[0]; }

// In place of shaders of DXVK's, which only the checks read
struct Light
{
   float4 position;
   float4 color;
};

cbuffer DxvkConstants : register(b0)
{
   Light light : packoffset(c3);
}

Texture2D<float4> dxvk_textures[2] : register(t0);

float4 DxvkLightPS() : SV_Target0 { return light.position + light.color; }

float4 DxvkArrayPS() : SV_Target0 { return dxvk_textures[1].Load(int3(0, 0, 0)); }
#endif
