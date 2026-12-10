// The world skinned and morph target VS' motion vector block (main.cpp "SkinnedMotion", SkinnedMotionTable.h), spliced before the
// stock VS' return by DXBC::SpliceBeforeReturn: the object motion with both positions relative to the camera. Compiled offline per
// permutation by the table's generator into SkinnedMotionTable.h; regenerate that header after editing.
// Inputs map to the stock VS' by semantic. "SPLICE_OUTPUT<i>" reads the stock's final value of output i of the table entry (0: the
// motion vector pair, 1: SV_Position). Output 0 replaces the stock motion vector pair.
// Permutations: BONES 4 (BLENDWEIGHT0 blend), 1 (BLENDINDICES0.x alone) or 0 (no bones: the draw's CB3 world in both frames),
// SHAPE (+ POSITION1.xyz * BLENDWEIGHT1.x), MORPH (the morph target loop again, with the previous weights main.cpp appends),
// MASKED (vertices the hiding mask collapsed to clip (0, 0, -1, 1) keep the stock value), W_ONE (position w = 1, else POSITION.w).
// MORPH_COUNT_ROW / MORPH_BASE_ROW: the shader's cb0 rows of the morph count and of the first pair (gen_viewmodel_vs.morph_loop).

#include "Includes/CameraRelative.hlsl"

#ifndef BONES
#define BONES 4
#endif
#ifndef SHAPE
#define SHAPE 0
#endif
#ifndef MORPH
#define MORPH 0
#endif
#ifndef MASKED
#define MASKED 0
#endif
#ifndef W_ONE
#define W_ONE 0
#endif
#ifndef MORPH_COUNT_ROW
#define MORPH_COUNT_ROW 1
#endif
#ifndef MORPH_BASE_ROW
#define MORPH_BASE_ROW 2
#endif

cbuffer cb0 : register(b0)
{
   float4 cb0[MORPH_BASE_ROW + 32];
}
cbuffer cb2 : register(b2)
{
   float4 cb2[14];
}
cbuffer cb3 : register(b3)
{
   float4 cb3[3];
}
cbuffer cb4 : register(b4)
{
   float4 cb4[432];
}
Buffer<float4> t0 : register(t0);

#if BONES == 4
// Palette row "offset" (0..2 current, 3..5 previous bones) of the 4 blended bones, relative to the camera
float4 LumaBlendedRow(int4 rows, float4 weights, int offset, float origin)
{
   return LumaRelativeRow(cb4[rows.x + offset], origin) * weights.x + LumaRelativeRow(cb4[rows.y + offset], origin) * weights.y + LumaRelativeRow(cb4[rows.z + offset], origin) * weights.z +
          LumaRelativeRow(cb4[rows.w + offset], origin) * weights.w;
}
#endif

void main(
    float4 position : POSITION0,
#if BONES == 4
    float4 weights : BLENDWEIGHT0,
#endif
#if BONES != 0
    float4 indices : BLENDINDICES0,
#endif
#if SHAPE
    float4 shape : POSITION1,
    float4 shape_weight : BLENDWEIGHT1,
#endif
#if MORPH
    uint vertex_id : SV_VertexID,
#endif
#if MASKED
    float2 stock_motion : SPLICE_OUTPUT0,
    float4 stock_position : SPLICE_OUTPUT1,
#endif
    out float2 motion : TEXCOORD0)
{
   const float3 luma_eye = cb2[13].xyz;
#if MORPH
   const int luma_morph_count = asint(cb0[MORPH_COUNT_ROW].x);
   const bool luma_morph_previous = asint(cb0[MORPH_COUNT_ROW].y) != 0;
   float3 luma_morphed = position.xyz;
   float3 luma_previous_morphed = luma_morphed;
   for (int luma_k = 0; luma_k < luma_morph_count; luma_k++)
   {
      const float4 luma_pair = cb0[MORPH_BASE_ROW + luma_k];
      const float4 luma_previous_pair = luma_morph_previous ? cb0[MORPH_BASE_ROW + luma_morph_count + luma_k] : luma_pair;
      const float3 luma_delta_a = t0.Load((int)luma_pair.x + (int)vertex_id).xyz;
      const float3 luma_delta_b = t0.Load((int)luma_pair.z + (int)vertex_id).xyz;
      luma_morphed = luma_delta_a * luma_pair.y + luma_morphed;
      luma_morphed = luma_delta_b * luma_pair.w + luma_morphed;
      luma_previous_morphed = luma_delta_a * luma_previous_pair.y + luma_previous_morphed;
      luma_previous_morphed = luma_delta_b * luma_previous_pair.w + luma_previous_morphed;
   }
#else
   const float3 luma_morphed = position.xyz;
   const float3 luma_previous_morphed = luma_morphed;
#endif
#if W_ONE
   const float luma_w = 1.0;
#else
   const float luma_w = position.w;
#endif
#if SHAPE
   const float4 luma_position = float4(shape.xyz * shape_weight.x + luma_morphed, luma_w);
   const float4 luma_previous_position = float4(shape.xyz * shape_weight.x + luma_previous_morphed, luma_w);
#else
   const float4 luma_position = float4(luma_morphed, luma_w);
   const float4 luma_previous_position = float4(luma_previous_morphed, luma_w);
#endif

#if BONES == 0
   const float4 luma_bone_0 = LumaRelativeRow(cb3[0], luma_eye.x);
   const float4 luma_bone_1 = LumaRelativeRow(cb3[1], luma_eye.y);
   const float4 luma_bone_2 = LumaRelativeRow(cb3[2], luma_eye.z);
   const float4 luma_bone_3 = luma_bone_0;
   const float4 luma_bone_4 = luma_bone_1;
   const float4 luma_bone_5 = luma_bone_2;
#elif BONES == 1
   const int luma_row = ((int)(indices.x * 765.299988)) * 2;
   const float4 luma_bone_0 = LumaRelativeRow(cb4[luma_row + 0], luma_eye.x);
   const float4 luma_bone_1 = LumaRelativeRow(cb4[luma_row + 1], luma_eye.y);
   const float4 luma_bone_2 = LumaRelativeRow(cb4[luma_row + 2], luma_eye.z);
   const float4 luma_bone_3 = LumaRelativeRow(cb4[luma_row + 3], luma_eye.x);
   const float4 luma_bone_4 = LumaRelativeRow(cb4[luma_row + 4], luma_eye.y);
   const float4 luma_bone_5 = LumaRelativeRow(cb4[luma_row + 5], luma_eye.z);
#else
   const int4 luma_rows = ((int4)(indices.xyzw * 765.299988)) * 2;
   const float4 luma_bone_0 = LumaBlendedRow(luma_rows, weights, 0, luma_eye.x);
   const float4 luma_bone_1 = LumaBlendedRow(luma_rows, weights, 1, luma_eye.y);
   const float4 luma_bone_2 = LumaBlendedRow(luma_rows, weights, 2, luma_eye.z);
   const float4 luma_bone_3 = LumaBlendedRow(luma_rows, weights, 3, luma_eye.x);
   const float4 luma_bone_4 = LumaBlendedRow(luma_rows, weights, 4, luma_eye.y);
   const float4 luma_bone_5 = LumaBlendedRow(luma_rows, weights, 5, luma_eye.z);
#endif
   const float3 luma_relative = float3(dot(luma_position, luma_bone_0), dot(luma_position, luma_bone_1), dot(luma_position, luma_bone_2));
   const float3 luma_previous_relative = float3(dot(luma_previous_position, luma_bone_3), dot(luma_previous_position, luma_bone_4), dot(luma_previous_position, luma_bone_5));
   motion = LumaClipMotion(LumaClipRelative(luma_relative, cb2[0], cb2[1], cb2[3]), LumaClipRelative(luma_previous_relative, cb2[0], cb2[1], cb2[3]));
#if MASKED
   // Hidden vertices keep the stock value: their triangles are hidden
   motion = any(stock_position != float4(0, 0, -1, 1)) ? motion : stock_motion;
#endif
}
