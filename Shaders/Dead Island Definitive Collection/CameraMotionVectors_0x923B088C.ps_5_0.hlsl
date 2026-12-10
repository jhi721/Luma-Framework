// blur_camera_blend.mat: camera motion vectors from depth, added (ONE/ONE) into 1_RG16F_MV over the object term. MV = UV delta
// cur - prev = (ndc(VP_cur X) - ndc(VP_prev X)) * mv_bias_scale.zw + mv_bias_scale.xy (the jitter compensation).
// Luma: projected relative to the camera (Includes/CameraRelative.hlsl "LumaCameraMotion"), with the previous camera position
// main.cpp uploads: the stock world-space math gives the first-person view model a per-frame noise of up to a pixel.
#include "Includes/CameraRelative.hlsl"

Texture2D<float4> s_depth : register(t0); // ZBUFFER (D32 float)
SamplerState s_depth_sampler : register(s0);

cbuffer CONST : register(b0)
{
   float4 mv_bias_scale : packoffset(c0);    // xy bias (jitter compensation), zw scale (0.5, -0.5)
   float4 prev_view_proj_x : packoffset(c1); // PREV_VIEWPROJ_XFORM rows, unjittered (row z, c3, unused)
   float4 prev_view_proj_y : packoffset(c2);
   float4 prev_view_proj_w : packoffset(c4);
}

// Engine per-view constants (same layout as Dying Light)
cbuffer CB2 : register(b2)
{
   float4 view_proj_x : packoffset(c0); // current (jittered) view-projection rows
   float4 view_proj_y : packoffset(c1);
   float4 view_proj_w : packoffset(c3);
   float4 depth_linearize : packoffset(c8);
   float4 pixel_to_view_ray : packoffset(c9);
   float4 view_to_world_x : packoffset(c10);
   float4 view_to_world_y : packoffset(c11);
   float4 view_to_world_z : packoffset(c12);
   float4 eye : packoffset(c13);
}

void main(float4 v0 : SV_POSITION0, float2 uv : TEXCOORD0, out float4 o0 : SV_TARGET0)
{
   LumaCameraMotionInputs inputs;
   inputs.mv_bias_scale = mv_bias_scale;
   inputs.prev_view_proj_x = prev_view_proj_x;
   inputs.prev_view_proj_y = prev_view_proj_y;
   inputs.prev_view_proj_w = prev_view_proj_w;
   inputs.view_proj_x = view_proj_x;
   inputs.view_proj_y = view_proj_y;
   inputs.view_proj_w = view_proj_w;
   inputs.depth_linearize = depth_linearize;
   inputs.pixel_to_view_ray = pixel_to_view_ray;
   inputs.view_to_world_x = view_to_world_x;
   inputs.view_to_world_y = view_to_world_y;
   inputs.view_to_world_z = view_to_world_z;
   inputs.eye = eye.xyz;
   o0.xy = LumaCameraMotion(inputs, v0.xy, s_depth.SampleLevel(s_depth_sampler, uv, 0).x);
   o0.zw = 0;
}
