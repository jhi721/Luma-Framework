// TrackingTest.cpp's shaders, compiled to SPIR-V by Run.py
float4 PositionVS([[vk::location(0)]] float2 position : POSITION) : SV_Position { return float4(position, 0.5, 1.0); }

float4 TargetPS() : SV_Target0 { return 0.5; }

void TwoTargetsPS(out float4 first : SV_Target0, out float4 second : SV_Target1)
{
   first = 0.25;
   second = 0.75;
}

// More than a UNORM target keeps, and Luma's in its place 2
float4 BrightPS() : SV_Target0 { return 3.0; }

struct Factors
{
   float unused;
   float factor;
};

[[vk::push_constant]] Factors factors;
[[vk::binding(0, 0)]] RWStructuredBuffer<float> result : register(u0);
[[vk::binding(0, 1)]] Texture2D<float4> images[2] : register(t0, space1);
[[vk::binding(1, 1)]] SamplerState image_sampler : register(s1, space1);
[[vk::binding(2, 1)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> stored : register(u2, space1);

// Between two texels' centers: 0.3 of the way with a linear sampler
[numthreads(1, 1, 1)] void OverriddenCS() { result[0] = images[1].SampleLevel(image_sampler, float2(0.4, 0.5), 0).r * factors.factor + stored[uint2(1, 0)].r; }

// The game's shader objects in the stages between the others, and in place of a vertex shader
struct Corner
{
   float4 position : SV_Position;
};

struct Levels
{
   float edges[3] : SV_TessFactor;
   float inside : SV_InsideTessFactor;
};

Levels GetLevels()
{
   Levels levels = {{1, 1, 1}, 1};
   return levels;
}

[domain("tri")][partitioning("integer")][outputtopology("triangle_cw")][outputcontrolpoints(3)][patchconstantfunc("GetLevels")] Corner CornerHS(
   InputPatch<Corner, 3> corners, uint index : SV_OutputControlPointID)
{
   return corners[index];
}

[domain("tri")] Corner CornerDS(Levels levels, float3 weights : SV_DomainLocation, const OutputPatch<Corner, 3> corners)
{
   Corner corner = {corners[0].position * weights.x + corners[1].position * weights.y + corners[2].position * weights.z};
   return corner;
}

[maxvertexcount(3)] void CornerGS(triangle Corner corners[3], inout TriangleStream<Corner> output)
{
   for (uint i = 0; i < 3; i++)
      output.Append(corners[i]);
}

// Until the second value is set, which nothing does: the driver gives up the device (nvidia-lostdevice)
[[vk::binding(0, 0)]] globallycoherent RWByteAddressBuffer rw_endless;

[numthreads(1, 1, 1)] void EndlessCS()
{
   uint count = 0;
   while (rw_endless.Load(4) != 0xFFFFFFFF)
      rw_endless.InterlockedAdd(0, 1, count);
}

#if __SHADER_TARGET_MAJOR == 6 && __SHADER_TARGET_MINOR >= 5
struct Payload
{
   uint unused;
};

groupshared Payload shared_payload;

[numthreads(1, 1, 1)] void TriangleAS()
{
   shared_payload.unused = 0;
   DispatchMesh(1, 1, 1, shared_payload);
}

[outputtopology("triangle")][numthreads(1, 1, 1)] void TriangleMS(out vertices Corner corners[3], out indices uint3 triangles[1])
{
   SetMeshOutputCounts(3, 1);
   for (uint i = 0; i < 3; i++)
      corners[i].position = float4(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0, 0.5, 1.0);
   triangles[0] = uint3(0, 1, 2);
}
#endif
