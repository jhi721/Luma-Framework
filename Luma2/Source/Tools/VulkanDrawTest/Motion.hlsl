// MotionTest.cpp's shaders, compiled to SPIR-V by Run.py
struct Object
{
   row_major float4x4 view_projection;
   row_major float3x4 world;
};

struct Bone
{
   row_major float3x4 transform;
};

[[vk::binding(0, 0)]] cbuffer Uniforms : register(b0)
{
   Object uniforms;
}

[[vk::binding(1, 0)]] StructuredBuffer<Bone> bones : register(t1);
[[vk::binding(1, 0)]] StructuredBuffer<float4> positions : register(t1);
[[vk::binding(1, 0)]] RWStructuredBuffer<float4> written : register(u1);
[[vk::push_constant]] Object pushed;

float4 Place(Object object, float3 position) { return mul(object.view_projection, float4(mul(object.world, float4(position, 1.0)), 1.0)); }

float4 MotionUniformVS([[vk::location(0)]] float3 position : POSITION) : SV_Position { return Place(uniforms, position); }

// "DrawIndex" is 0 in a command with one draw
float4 MotionNumberedVS([[vk::location(0)]] float3 position : POSITION, [[vk::builtin("DrawIndex")]] uint draw : DRAW) : SV_Position { return Place(uniforms, position + float3(0.0, 0.0, draw * 0.001)); }

float4 MotionPushVS([[vk::location(0)]] float3 position : POSITION) : SV_Position { return Place(pushed, position); }

float4 MotionInstancedVS([[vk::location(0)]] float3 position : POSITION, uint instance : SV_InstanceID) : SV_Position
{
   return Place(uniforms, mul(bones[instance].transform, float4(position, 1.0)));
}

float4 MotionSkinnedVS([[vk::location(0)]] float3 position : POSITION, [[vk::location(1)]] uint bone : BONE) : SV_Position
{
   return Place(uniforms, mul(bones[bone].transform, float4(position, 1.0)));
}

float4 MotionStreamVS(uint vertex : SV_VertexID) : SV_Position { return Place(uniforms, positions[vertex].xyz); }

// The last bone, by the size of the buffer
float4 MotionLastVS([[vk::location(0)]] float3 position : POSITION) : SV_Position
{
   uint count, stride;
   bones.GetDimensions(count, stride);
   return Place(uniforms, mul(bones[count - 1].transform, float4(position, 1.0)));
}

float4 MotionOffsetVS([[vk::location(0)]] float3 position : POSITION, [[vk::location(1)]] float2 offset : OFFSET) : SV_Position
{
   return Place(uniforms, position + float3(offset, 0.0));
}

// The quad without any input
float4 MotionPlainVS(uint vertex : SV_VertexID) : SV_Position
{
   const float2 corner = float2(vertex == 1 || vertex == 2 || vertex == 4, vertex == 2 || vertex == 4 || vertex == 5);
   return float4(corner * 0.5 - 0.25, 0.5, 1.0);
}

// The same, replaced by Shaders/Motion.vs_5_0.hlsl
float4 MotionReplacedVS(uint vertex : SV_VertexID) : SV_Position { return MotionPlainVS(vertex) + float4(0.0, 0.0, 0.125, 0.0); }

float4 MotionWritingVS(uint vertex : SV_VertexID) : SV_Position
{
   written[vertex] = 1.0;
   return MotionPlainVS(vertex);
}

struct Corner
{
   float4 position : SV_Position;
};

struct Factors
{
   float edges[3] : SV_TessFactor;
   float inside : SV_InsideTessFactor;
};

[maxvertexcount(3)] void MotionGS(triangle Corner corners[3], inout TriangleStream<Corner> output) {
   for (uint i = 0; i < 3; i++)
      output.Append(corners[i]);
}

#if __SHADER_TARGET_MAJOR == 6 && __SHADER_TARGET_MINOR >= 5
   // MotionPlainVS' quad
   [outputtopology("triangle")][numthreads(1, 1, 1)] void MotionMS(out vertices Corner corners[4], out indices uint3 triangles[2])
{
   SetMeshOutputCounts(4, 2);
   for (uint i = 0; i < 4; i++)
      corners[i].position = float4(float2(i % 2, i / 2) * 0.5 - 0.25, 0.5, 1.0);
   triangles[0] = uint3(0, 1, 2);
   triangles[1] = uint3(1, 3, 2);
}
#endif

Factors GetFactors(InputPatch<Corner, 3> corners)
{
   Factors factors;
   factors.edges[0] = factors.edges[1] = factors.edges[2] = factors.inside = 1.0;
   return factors;
}

[domain("tri")]
   [partitioning("integer")]
   [outputtopology("triangle_cw")]
   [outputcontrolpoints(3)]
   [patchconstantfunc("GetFactors")] Corner
   MotionHS(InputPatch<Corner, 3> corners, uint index : SV_OutputControlPointID) { return corners[index]; }

      [domain("tri")] Corner MotionDS(Factors factors, float3 weights : SV_DomainLocation, const OutputPatch<Corner, 3> corners)
{
   Corner corner;
   corner.position = corners[0].position * weights.x + corners[1].position * weights.y + corners[2].position * weights.z;
   return corner;
}

float4 MotionPS() : SV_Target0 { return 0.5; }

// An alpha blended draw's, above 1 as an HDR scene's
float4 MotionGlassPS() : SV_Target0 { return float4(3.0, 0.5, 1.0, 0.25); }

float4 MotionHalfPS() : SV_Target0 { return float4(1.0, 1.0, 1.0, 0.5); }

float4 MotionDensePS() : SV_Target0 { return float4(1.0, 1.0, 1.0, 0.75); }

struct Varyings
{
   float4 position : SV_Position;
   [[vk::location(0)]] float3 color : COLOR;
   [[vk::location(1)]] float alpha : ALPHA;
};

Varyings MotionVaryingVS([[vk::location(0)]] float3 position : POSITION)
{
   Varyings output;
   output.position = Place(uniforms, position);
   output.color = 1.0;
   output.alpha = 0.5;
   return output;
}

// Its alpha, and what it discards, are from the vertex shader
float4 MotionVaryingPS(Varyings input) : SV_Target0
{
   if (input.color.x < 0.5)
      discard;
   return float4(input.color, input.alpha);
}

float2 MotionNoAlphaPS() : SV_Target0 { return 0.5; }

// Every other column of pixels
float4 MotionCutPS(float4 position : SV_Position) : SV_Target0
{
   if (uint(position.x) % 2 != 0)
      discard;
   return 0.5;
}

float4 MotionDepthPS(float4 position : SV_Position, out float depth : SV_Depth) : SV_Target0
{
   depth = position.z * 0.5;
   return 0.5;
}

// Replaced by Shaders/Motion.ps_5_0.hlsl, and by Shaders/MotionLuma.ps_5_0.hlsl which reads Luma's cbuffers
float4 MotionReplacedPS() : SV_Target0 { return float4(1.0, 1.0, 1.0, 0.25); }

float4 MotionLumaPS() : SV_Target0 { return float4(0.5, 1.0, 1.0, 0.25); }
