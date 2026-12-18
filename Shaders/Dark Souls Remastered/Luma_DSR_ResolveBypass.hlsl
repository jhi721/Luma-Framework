// Dark Souls Remastered - the TAA resolve 0xBC8A0BAF's stand-in while Super Resolution or SMAA T2x replaces the game's TAA (main.cpp
// "DrawTAAResolve"), drawn with the resolve's state. o0: t0 as is, the upscaler's output (bound by Luma, at the targets' size) or, under
// T2x, the jittered scene (T2x resolves after the tonemap). o1: the resolve's motion blur input (ported from its disassembly) with the jitter
// taken out of the position it rebuilds from the depth: Luma's jitter goes through the game's table into the jittered view-clip only,
// not into the inverse and previous view-clip rows the reprojection reads.

#include "Includes/Common.hlsl"
// After "Common.hlsl" (LumaData)
#include "Includes/ResolveGlobals.hlsl"

SamplerState depth_sampler : register(s2);
SamplerState object_motion_sampler : register(s3);
Texture2D<float4> scene : register(t0);
Texture2D<float4> scene_depth : register(t2);           // R24 scene depth, forward Z
Texture2D<float4> object_motion_vectors : register(t3); // Current minus previous UV with y negated where x < 1, else the sentinel

void main(float4 v0 : SV_Position0, float2 uv : TEXCOORD0, out float4 o0 : SV_Target0, out float2 o1 : SV_Target1)
{
   o0 = float4(scene.Load(int3(v0.xy, 0)).rgb, 1.0);

   // The size of the depth and of the object motion vectors, smaller than the targets with a render scale
   float2 scene_size;
   scene_depth.GetDimensions(scene_size.x, scene_size.y);
   // The nearest depth of the gathered quad and its texel offset (gather order x (-1, 1), y (1, 1), z (1, -1), w (-1, -1)), the first on ties
   const float4 depths = scene_depth.Gather(depth_sampler, uv);
   float3 nearest = float3(-1.0, 1.0, depths.x);
   if (depths.y < nearest.z)
   {
      nearest = float3(1.0, 1.0, depths.y);
   }
   if (depths.z < nearest.z)
   {
      nearest = float3(1.0, -1.0, depths.z);
   }
   if (depths.w < nearest.z)
   {
      nearest = float3(-1.0, -1.0, depths.w);
   }
   const float2 dilated_uv = nearest.xy / scene_size + uv;
   const float linear_depth = depth_linearize.w / (nearest.z * depth_linearize.z + depth_linearize.y);

   const float2 ndc = dilated_uv * float2(2.0, -2.0) + float2(-1.0, 1.0) - JitterRT;
   const float4 position = mul(inverse_view_clip, float4(ndc, nearest.z, 1.0));
   const float4 previous = mul(previous_view_clip, float4(position.xyz / position.w + camera_delta.xyz, 1.0));
   const float2 previous_uv = previous.xy / previous.w * float2(0.5, -0.5) + 0.5;
   float2 motion = ndc * float2(0.5, -0.5) + 0.5 - previous_uv;

   const float2 object_motion = object_motion_vectors.SampleLevel(object_motion_sampler, dilated_uv, 0.0).xy;
   if (object_motion.x < 1.0)
   {
      motion = float2(object_motion.x, -object_motion.y);
   }
   // Negative where the center pixel is an object's
   const bool object_pixel = object_motion_vectors.Load(int3(uv * scene_size, 0)).x < 1.0;
   o1.y = (object_pixel ? -linear_depth : linear_depth);
   motion *= saturate(rsqrt(dot(motion, motion)) * blur_scale.z);
   o1.x = 1.0 / length(motion * blur_scale.xy);
}
