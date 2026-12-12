// Chrome Engine (Dead Island DE, Riptide DE, Dying Light): the spinning ceiling fan VS 0x10C36AF9 (int_fan_a_on, int_fan_b_on),
// hand written from its listing. The blades turn by a rotation in the material's cb0 rows 1..3 (weighted per vertex by COLOR0.y),
// then the instance world; the stock VS writes a zero object motion. main.cpp binds the last frame's copy of this fan's cb0 at b10
// (kept per fan, by material and instance world; null when there is none yet) and the instance worlds (Includes/InstancePrevious.hlsl).
// The block before the return writes uv(current) - uv(previous), both positions relative to the camera, and the camera pass adds
// the camera motion.
#include "Includes/CameraRelative.hlsl"
#include "Includes/Common.hlsl"
#include "Includes/InstancePrevious.hlsl"
cbuffer cb2 : register(b2)
{
   float4 cb2[14];
}

cbuffer cb0 : register(b0)
{
   float4 cb0[4];
}

// The material's cb0 of the last frame, all zero when unbound
cbuffer LumaFanPrevious : register(b10)
{
   float4 luma_previous_material[4];
}

void main(
    float4 v0 : POSITION0,
    float4 v1 : COLOR0,
    float3 v2 : NORMAL0,
    float4 v3 : TANGENT0,
    float2 v4 : TEXCOORD0,
    float4 v5 : TEXCOORD4,
    float4 v6 : TEXCOORD5,
    float4 v7 : TEXCOORD6,
    float4 v8 : TEXCOORD7,
    uint luma_instance_id : SV_InstanceID,
    out float4 o0 : SV_Position0,
    out float2 o1 : TEXCOORD0,
    out float2 p1 : TEXCOORD4,
    out float3 o2 : TEXCOORD1,
    out float3 o3 : TEXCOORD2,
    out float3 o4 : TEXCOORD3)
{
   float4 r0, r1, r2;

   r0.x = dot(v0.xyzw, cb0[1].xyzw);
   r0.y = dot(v0.xyzw, cb0[2].xyzw);
   r0.z = dot(v0.xyzw, cb0[3].xyzw);
   r0.w = 1;
   r0.xyzw = r0.xyzw - v0.xyzw;
   r0.xyzw = v1.yyyy * r0.xyzw + v0.xyzw;
   const float4 luma_local = r0;
   r1.x = dot(r0.xyzw, v5.xyzw);
   r1.y = dot(r0.xyzw, v6.xyzw);
   r1.z = dot(r0.xyzw, v7.xyzw);
   r1.w = 1;
   o0.x = dot(r1.xyzw, cb2[0].xyzw);
   o0.y = dot(r1.xyzw, cb2[1].xyzw);
   o0.z = dot(r1.xyzw, cb2[2].xyzw);
   o0.w = dot(r1.xyzw, cb2[3].xyzw);
   o1.xy = v4.xy * cb0[0].ww;
   p1.xy = float2(0, 0);
   r0.x = dot(v2.xyz, cb0[1].xyz);
   r0.y = dot(v2.xyz, cb0[2].xyz);
   r0.z = dot(v2.xyz, cb0[3].xyz);
   r0.xyz = r0.xyz - v2.xyz;
   r0.xyz = v1.yyy * r0.xyz + v2.xyz;
   r1.x = dot(r0.xyz, v5.xyz);
   r1.y = dot(r0.xyz, v6.xyz);
   r1.z = dot(r0.xyz, v7.xyz);
   r0.x = dot(r1.xyz, cb2[4].xyz);
   r0.y = dot(r1.xyz, cb2[5].xyz);
   r0.z = dot(r1.xyz, cb2[6].xyz);
   r0.w = dot(r0.xyz, r0.xyz);
   r0.w = rsqrt(r0.w);
   r0.xyz = r0.www * r0.xyz;
   r1.x = dot(v3.xyz, cb0[1].xyz);
   r1.y = dot(v3.xyz, cb0[2].xyz);
   r1.z = dot(v3.xyz, cb0[3].xyz);
   r1.xyz = r1.xyz - v3.xyz;
   r1.xyz = v1.yyy * r1.xyz + v3.xyz;
   r2.x = dot(r1.xyz, v5.xyz);
   r2.y = dot(r1.xyz, v6.xyz);
   r2.z = dot(r1.xyz, v7.xyz);
   r1.x = dot(r2.xyz, cb2[4].xyz);
   r1.y = dot(r2.xyz, cb2[5].xyz);
   r1.z = dot(r2.xyz, cb2[6].xyz);
   r0.w = dot(r1.xyz, r1.xyz);
   r0.w = rsqrt(r0.w);
   r1.xyz = r0.www * r1.xyz;
   r2.xyz = r0.zxy * r1.yzx;
   r2.xyz = r0.yzx * r1.zxy - r2.xyz;
   o4.xyz = r0.xyz;
   o3.xyz = r1.xyz;
   o2.xyz = r2.xyz * v3.www;

   // Luma: the blades' motion from the last frame's rotation, and the instance's from its previous world (each the current one when
   // unknown), relative to the camera, see the header
   float4 luma_previous_local = luma_local;
   const bool luma_rotated = any(luma_previous_material[1] != 0.0) && any(asuint(luma_previous_material[1]) != asuint(cb0[1]) || asuint(luma_previous_material[2]) != asuint(cb0[2]) || asuint(luma_previous_material[3]) != asuint(cb0[3]));
   if (luma_rotated)
   {
      const float4 luma_rotated_local = float4(dot(v0, luma_previous_material[1]), dot(v0, luma_previous_material[2]), dot(v0, luma_previous_material[3]), 1.0);
      luma_previous_local = v1.yyyy * (luma_rotated_local - v0) + v0;
   }
   float4 luma_previous_world_0, luma_previous_world_1, luma_previous_world_2;
   const bool luma_moved = LumaInstancePreviousWorld(luma_instance_id, v5, v6, v7, luma_previous_world_0, luma_previous_world_1, luma_previous_world_2);
   [branch] if (luma_rotated || luma_moved)
   {
      const float3 luma_eye = cb2[13].xyz;
      p1.xy = LumaClipMotion(LumaClipRelative(LumaRelativePosition(luma_local, v5, v6, v7, luma_eye), cb2[0], cb2[1], cb2[3]),
                             LumaClipRelative(LumaRelativePosition(luma_previous_local, luma_previous_world_0, luma_previous_world_1, luma_previous_world_2, luma_eye), cb2[0], cb2[1], cb2[3]));
   }
   return;
}
