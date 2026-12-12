// The motion vector blocks main.cpp splices before the stock shader's return ("DXBC::SpliceBeforeReturn", "MotionSpliceShader"
// in MotionSpliceTypes.h): the world skinned and morph target VS, the first-person view model VS, the rigid instanced world VS
// and the camera motion PS. The table's generator compiles them offline per permutation into DeadIsland/ and
// DyingLight/MotionSpliceTable.h: regenerate those headers after editing this file.
// Inputs map to the stock shader's by semantic. "SPLICE_OUTPUT<i>" reads the stock's final value of output read i of the table entry.
//
// VIEW_MODEL 0, world skinned and morph target VS: the object motion with both positions relative to the camera. SPLICE_OUTPUT0 is
// the motion vector pair, SPLICE_OUTPUT1 SV_Position. Output 0 replaces the stock motion vector pair.
// Permutations: BONES 4 (BLENDWEIGHT0 blend), 1 (BLENDINDICES0.x alone) or 0 (no bones: the draw's CB3 world in both frames),
// SHAPE (+ POSITION1.xyz * BLENDWEIGHT1.x), MORPH (the morph target loop again, with the previous weights main.cpp appends),
// MASKED (vertices the hiding mask collapsed to clip (0, 0, -1, 1) keep the stock value), W_ONE (position w = 1, else POSITION.w).
// MORPH_COUNT_ROW / MORPH_BASE_ROW: the shader's cb0 rows of the morph count and of the first pair (from the census).
//
// VIEW_MODEL 1 (skinned: BONES 4 or 1, MORPH) and 2 (rigid instanced, world rows in TEXCOORD4..6), the first-person view model VS:
// the stock VS projects in world space and cancels the camera motion: oA = (clip x, y, previous camera clip x, y), oB = (clip w,
// previous camera clip w, 0, 0) or (0, 0, clip w, previous camera clip w), and its PS writes the cancel plus the zero pair. Here the
// projection is relative to the camera (fp32 world coordinates wobble the view model) and the cancel is undone (oA.zw = oA.xy,
// previous w = current w); the zero pair gets the object motion under the previous camera, from the previous bones (palette rows
// 2 * index + 3..5) or the previous world main.cpp uploads (b11); the camera pass then adds the camera motion.
// SPLICE_OUTPUT0 is SV_Position (its z kept), SPLICE_OUTPUT1 oB (its other lanes kept). Outputs: 0 SV_Position, 1 oA, 2 oB, 3 the
// motion pair (oB's free lanes, or another register for melee weapons). PREV_VP_ROW: the cb0 row of the previous view-projection's
// x (y at + 1, w at + 3). W_CUR: oB's lane of the current clip w (0 or 2), the previous one follows it. PAIR_IN_OB: the PS adds
// oB's own free lanes, which hold no motion (a hair strand offset): the motion goes there, and there is neither output 3 nor
// SPLICE_OUTPUT1.
//
// RIGID_WORLD, the rigid instanced world VS (world rows in TEXCOORD4..6) whose stock motion vector pair is a literal zero: for an
// instance main.cpp found moved (Includes/InstancePrevious.hlsl, t32 by SV_InstanceID, which the stock lacks) the pair becomes the
// object motion, both positions relative to the camera; else it keeps the stock value. SPLICE_OUTPUT0 and output 0: the pair.
//
// CAMERA_MOTION_PS (ps_5_0), the water surface and particle PS drawn after the camera pass without depth or motion vectors of
// their own: output 0, added to the stock as SV_Target6 (the motion vectors main.cpp binds at slot 6), is their camera motion at
// their own depth, weighted by the RT0 alpha (blended like the color by alpha blending draws, overwritten by opaque ones).
// SPLICE_OUTPUT0: the stock SV_Target0, read for its alpha with TARGET0_ALPHA (else the weight is 1).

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
#ifndef VIEW_MODEL
#define VIEW_MODEL 0
#endif
#ifndef PREV_VP_ROW
#define PREV_VP_ROW 1
#endif
#ifndef W_CUR
#define W_CUR 0
#endif
#ifndef PAIR_IN_OB
#define PAIR_IN_OB 0
#endif
#ifndef RIGID_WORLD
#define RIGID_WORLD 0
#endif
#ifndef CAMERA_MOTION_PS
#define CAMERA_MOTION_PS 0
#endif
#ifndef TARGET0_ALPHA
#define TARGET0_ALPHA 1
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

#if BONES != 0
// Palette row "offset" (0..2 current, 3..5 previous bones) of the vertex's bones (BONES 4: blended by "weights", 1: BLENDINDICES0.x
// alone), relative to the camera
float4 LumaPaletteBone(float4 indices, float4 weights, int offset, float origin)
{
#if BONES == 4
   const int4 rows = ((int4)(indices.xyzw * 765.299988)) * 2;
   return LumaRelativeRow(cb4[rows.x + offset], origin) * weights.x + LumaRelativeRow(cb4[rows.y + offset], origin) * weights.y + LumaRelativeRow(cb4[rows.z + offset], origin) * weights.z +
          LumaRelativeRow(cb4[rows.w + offset], origin) * weights.w;
#else
   return LumaRelativeRow(cb4[((int)(indices.x * 765.299988)) * 2 + offset], origin);
#endif
}
#endif

#if MORPH
// The position after the morph target loop, with the current weights and with the previous ones main.cpp appends after them (the
// current ones again without)
void LumaMorph(float3 position, uint vertex_id, out float3 luma_morphed, out float3 luma_previous_morphed)
{
   const int luma_morph_count = asint(cb0[MORPH_COUNT_ROW].x);
   const bool luma_morph_previous = asint(cb0[MORPH_COUNT_ROW].y) != 0;
   luma_morphed = position;
   luma_previous_morphed = position;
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
}
#endif

#if CAMERA_MOTION_PS
// GPU copies of the camera motion pass's b0 and b2, made by main.cpp right before that pass
cbuffer LumaCameraView : register(b9)
{
   float4 luma_camera_view[14];
}
cbuffer LumaCameraMotionConstants : register(b10)
{
   float4 luma_camera_motion[5];
}

void main(
    float4 position : SV_Position0,
#if TARGET0_ALPHA
    float4 stock_target : SPLICE_OUTPUT0,
#endif
    out float4 motion_vector : SV_Target0)
{
#if TARGET0_ALPHA
   const float alpha = stock_target.w;
#else
   const float alpha = 1.0;
#endif
   motion_vector = float4(LumaCameraMotion(LumaCameraMotionInputsFromRows(luma_camera_motion, luma_camera_view), position.xy, position.z), 0, saturate(alpha * 5 - 2));
}
#elif RIGID_WORLD
#include "Includes/InstancePrevious.hlsl"

void main(
    float4 position : POSITION0,
    float4 world_row_0 : TEXCOORD4,
    float4 world_row_1 : TEXCOORD5,
    float4 world_row_2 : TEXCOORD6,
    uint instance_id : SV_InstanceID,
    float2 stock_motion : SPLICE_OUTPUT0,
    out float2 motion : TEXCOORD0)
{
   motion = stock_motion;
   float4 luma_previous_world_0, luma_previous_world_1, luma_previous_world_2;
   [branch] if (LumaInstancePreviousWorld(instance_id, world_row_0, world_row_1, world_row_2, luma_previous_world_0, luma_previous_world_1, luma_previous_world_2))
   {
      const float3 luma_eye = cb2[13].xyz;
      motion = LumaClipMotion(LumaClipRelative(LumaRelativePosition(position, world_row_0, world_row_1, world_row_2, luma_eye), cb2[0], cb2[1], cb2[3]),
                              LumaClipRelative(LumaRelativePosition(position, luma_previous_world_0, luma_previous_world_1, luma_previous_world_2, luma_eye), cb2[0], cb2[1], cb2[3]));
   }
}
#elif VIEW_MODEL == 0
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
   float3 luma_morphed, luma_previous_morphed;
   LumaMorph(position.xyz, vertex_id, luma_morphed, luma_previous_morphed);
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
#else
#if BONES != 4
   const float4 weights = 1.0;
#endif
   const float4 luma_bone_0 = LumaPaletteBone(indices, weights, 0, luma_eye.x);
   const float4 luma_bone_1 = LumaPaletteBone(indices, weights, 1, luma_eye.y);
   const float4 luma_bone_2 = LumaPaletteBone(indices, weights, 2, luma_eye.z);
   const float4 luma_bone_3 = LumaPaletteBone(indices, weights, 3, luma_eye.x);
   const float4 luma_bone_4 = LumaPaletteBone(indices, weights, 4, luma_eye.y);
   const float4 luma_bone_5 = LumaPaletteBone(indices, weights, 5, luma_eye.z);
#endif
   const float3 luma_relative = float3(dot(luma_position, luma_bone_0), dot(luma_position, luma_bone_1), dot(luma_position, luma_bone_2));
   const float3 luma_previous_relative = float3(dot(luma_previous_position, luma_bone_3), dot(luma_previous_position, luma_bone_4), dot(luma_previous_position, luma_bone_5));
   motion = LumaClipMotion(LumaClipRelative(luma_relative, cb2[0], cb2[1], cb2[3]), LumaClipRelative(luma_previous_relative, cb2[0], cb2[1], cb2[3]));
#if MASKED
   // Hidden vertices keep the stock value: their triangles are hidden
   motion = any(stock_position != float4(0, 0, -1, 1)) ? motion : stock_motion;
#endif
}
#else
void main(
    float4 position : POSITION0,
#if VIEW_MODEL == 1
#if BONES == 4
    float4 weights : BLENDWEIGHT0,
#endif
    float4 indices : BLENDINDICES0,
#if MORPH
    uint vertex_id : SV_VertexID,
#endif
#else
    float4 world_row_0 : TEXCOORD4,
    float4 world_row_1 : TEXCOORD5,
    float4 world_row_2 : TEXCOORD6,
#endif
    float4 stock_position : SPLICE_OUTPUT0,
#if !PAIR_IN_OB
    float4 stock_ob : SPLICE_OUTPUT1,
#endif
    out float4 sv_position : TEXCOORD0,
    out float4 oa : TEXCOORD1,
#if PAIR_IN_OB
    out float4 ob : TEXCOORD2)
#else
    out float4 ob : TEXCOORD2,
    out float2 motion : TEXCOORD3)
#endif
{
   const float3 luma_eye = cb2[13].xyz;
#if VIEW_MODEL == 1
#if BONES != 4
   const float4 weights = 1.0;
#endif
#if MORPH
   float3 luma_morphed, luma_previous_morphed;
   LumaMorph(position.xyz, vertex_id, luma_morphed, luma_previous_morphed);
   const float4 luma_position = float4(luma_morphed, position.w);
   const float4 luma_previous_position = float4(luma_previous_morphed, position.w);
#else
   const float4 luma_position = position.xyzw;
   const float4 luma_previous_position = position.xyzw;
#endif
   const float4 luma_bone_0 = LumaPaletteBone(indices, weights, 0, luma_eye.x);
   const float4 luma_bone_1 = LumaPaletteBone(indices, weights, 1, luma_eye.y);
   const float4 luma_bone_2 = LumaPaletteBone(indices, weights, 2, luma_eye.z);
   const float3 luma_relative = float3(dot(luma_position, luma_bone_0), dot(luma_position, luma_bone_1), dot(luma_position, luma_bone_2));
#else
   const float3 luma_relative = LumaRelativePosition(position.xyzw, world_row_0.xyzw, world_row_1.xyzw, world_row_2.xyzw, luma_eye);
#endif
   const float3 luma_clip = LumaClipRelative(luma_relative, cb2[0], cb2[1], cb2[3]);
   const float3 luma_previous_eye = LumaPreviousEye(luma_eye);
#if VIEW_MODEL == 1
   const float4 luma_bone_3 = LumaPaletteBone(indices, weights, 3, luma_previous_eye.x);
   const float4 luma_bone_4 = LumaPaletteBone(indices, weights, 4, luma_previous_eye.y);
   const float4 luma_bone_5 = LumaPaletteBone(indices, weights, 5, luma_previous_eye.z);
   const float3 luma_previous_relative = float3(dot(luma_previous_position, luma_bone_3), dot(luma_previous_position, luma_bone_4), dot(luma_previous_position, luma_bone_5));
#else
   const float3x4 luma_previous_world = LumaRigidPreviousWorld(world_row_0.xyzw, world_row_1.xyzw, world_row_2.xyzw);
   const float3 luma_previous_relative = LumaRelativePosition(position.xyzw, luma_previous_world[0], luma_previous_world[1], luma_previous_world[2], luma_previous_eye);
#endif
   const float3 luma_previous_camera_clip = LumaClipRelative(luma_relative + (luma_eye - luma_previous_eye), cb0[PREV_VP_ROW], cb0[PREV_VP_ROW + 1], cb0[PREV_VP_ROW + 3]);
   const float3 luma_previous_clip = LumaClipRelative(luma_previous_relative, cb0[PREV_VP_ROW], cb0[PREV_VP_ROW + 1], cb0[PREV_VP_ROW + 3]);
   sv_position = float4(luma_clip.xy, stock_position.z, luma_clip.z);
   oa = luma_clip.xyxy;
#if PAIR_IN_OB && W_CUR == 0
   ob = float4(luma_clip.zz, LumaClipMotion(luma_previous_camera_clip, luma_previous_clip));
#elif PAIR_IN_OB
   ob = float4(LumaClipMotion(luma_previous_camera_clip, luma_previous_clip), luma_clip.zz);
#elif W_CUR == 0
   ob = float4(luma_clip.zz, stock_ob.zw);
#else
   ob = float4(stock_ob.xy, luma_clip.zz);
#endif
#if !PAIR_IN_OB
   motion = LumaClipMotion(luma_previous_camera_clip, luma_previous_clip);
#endif
}
#endif
