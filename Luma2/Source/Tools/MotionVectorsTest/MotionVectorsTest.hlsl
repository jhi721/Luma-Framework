// The game's shaders and fill of MotionVectorsTest.cpp

#include "../../../Resources/Global/Shaders/Includes/Effects/MotionVectorFill.hlsl"

// Every layout's matrices in one buffer (`Constants` in MotionVectorsTest.cpp): each shader reads its own
cbuffer Object : register(b0)
{
   float4 padding;
   row_major float3x4 world; // c1
   row_major float4x4 view_projection; // c4
   row_major float4x4 row_world_view_projection; // c8, row vectors
   row_major float4x4 view; // c12
   row_major float4x4 projection; // c16
   row_major float4x4 world_view; // c20
   float4 pre_view_translation; // c24
   float4 padding2[3];
   row_major float4x4 row_translated_view_projection; // c28, row vectors
   row_major float4x4 row_translated_world; // c32, row vectors
};

float4 VP_VS(float3 position : POSITION) : SV_Position
{
   return mul(view_projection, float4(mul(world, float4(position, 1.0)), 1.0));
}

float4 WVP_VS(float3 position : POSITION) : SV_Position
{
   return mul(float4(position, 1.0), row_world_view_projection);
}

float4 V_P_VS(float3 position : POSITION) : SV_Position
{
   return mul(projection, mul(view, float4(mul(world, float4(position, 1.0)), 1.0)));
}

float4 WV_P_VS(float3 position : POSITION) : SV_Position
{
   return mul(projection, float4(mul((float3x4)world_view, float4(position, 1.0)), 1.0));
}

void PVT_VS(float3 position : POSITION, out float3 absolute_position : TEXCOORD0, out float4 clip : SV_Position)
{
   const float4 translated = mul(float4(position, 1.0), row_translated_world);
   absolute_position = translated.xyz - pre_view_translation.xyz;
   clip = mul(translated, row_translated_view_projection);
}

// The matrices from the buffer's first row on, and the vertices moved by a palette in a resource
cbuffer SkinnedObject : register(b0)
{
   row_major float4x4 skinned_view_projection; // c0, row vectors
   row_major float4x4 skinned_world; // c4, row vectors
   float bone; // c8, negative: not skinned
};

StructuredBuffer<float3> palette : register(t0);
StructuredBuffer<float3> pulled_vertices : register(t1);

float4 Skinned_VS(float3 position : POSITION) : SV_Position
{
   if (bone >= 0.0)
      position += palette[uint(bone)];
   return mul(mul(float4(position, 1.0), skinned_world), skinned_view_projection);
}

// No vertex buffer, and no camera (another buffer layout, its first row isn't read)
float4 Pulled_VS(uint id : SV_VertexID) : SV_Position
{
   return mul(float4(pulled_vertices[id], 1.0), row_world_view_projection);
}

float4 Opaque_PS() : SV_Target
{
   return float4(0.25, 0.5, 0.75, 1.0);
}

float4 Blended_PS() : SV_Target
{
   return float4(0.5, 0.5, 0.5, 0.75);
}

// Premultiplied, only its color adds
float4 Glow_PS() : SV_Target
{
   return float4(3.0, 1.0, 0.0, 0.0);
}

float4 Replacement_PS() : SV_Target
{
   return float4(1.0, 0.0, 0.0, 1.0);
}

cbuffer Fill : register(b0)
{
   row_major float4x4 reprojection;
   float2 jitter_ndc;
   float fill_depth;
};

Texture2D<float2> mask_input : register(t0);
RWTexture2D<float2> motion_vectors : register(u0);
RWTexture2D<float> device_depth : register(u1);
RWTexture2D<float> reactive : register(u2);
RWTexture2D<float> transparency : register(u3);

[numthreads(8, 8, 1)] void Fill_CS(uint3 id : SV_DispatchThreadID) {
   uint2 size;
   motion_vectors.GetDimensions(size.x, size.y);
   if (any(id.xy >= size))
      return;
   WriteFsrMasks(reactive, transparency, id.xy, mask_input.Load(int3(id.xy, 0)), 1.0, 0.0);
   device_depth[id.xy] = fill_depth;
   if (!IsObjectMotion(motion_vectors[id.xy]))
      WriteCameraMotion(motion_vectors, id.xy, size, reprojection, jitter_ndc, fill_depth);
}
