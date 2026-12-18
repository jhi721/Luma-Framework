// Dark Souls Remastered - the motion blur's tiles 0x2C94C2ED with a render scale (main.cpp "DrawMotionBlurTiles"), ported from its
// disassembly. Each tile is the longest motion of 64x64 output pixels, taken from every other pixel. The game sizes the tiles from its
// inputs, which are at the scene's size, while the blur runs at the output size. Here the inputs are read at the output's pixels (nearest).

#include "Includes/Common.hlsl"

#define OutputSizeRT uint2(LumaData.CustomData1, LumaData.CustomData2)

cbuffer Constants : register(b0)
{
   row_major float4x4 inverse_view_clip;
   row_major float4x4 previous_view_clip;
   float4 camera_delta;
   float4 unused_scene_size;
   float4 blur_scale; // xy scale, z maximum length
}

Texture2D<float2> object_motion_vectors : register(t0); // Current minus previous UV with y negated where x < 1, else the sentinel
Texture2D<float> scene_depth : register(t1);            // R24 scene depth, forward Z
RWTexture2D<float2> tiles : register(u0);

groupshared float2 motions[16][16];

float2 Longest(float2 a, float2 b)
{
   return dot(a, a) < dot(b, b) ? b : a;
}

float2 GetMotion(uint2 pixel, uint2 input_size)
{
   // The last tiles can go past the output's edges, where there's no motion
   if (any(pixel >= OutputSizeRT))
      return 0.0;
   const int3 texel = int3((pixel + 0.5) * input_size / OutputSizeRT, 0);
   const float2 uv = pixel / float2(OutputSizeRT);
   const float2 object_motion = object_motion_vectors.Load(texel);
   float2 motion = float2(object_motion.x, -object_motion.y);
   if (object_motion.x >= 1.0)
   {
      const float4 position = mul(inverse_view_clip, float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), scene_depth.Load(texel), 1.0));
      const float4 previous = mul(previous_view_clip, float4(position.xyz / position.w + camera_delta.xyz, 1.0));
      motion = uv - (previous.xy / previous.w * float2(0.5, -0.5) + 0.5);
   }
   return motion * saturate(rsqrt(dot(motion, motion)) * blur_scale.z) * blur_scale.xy;
}

[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint3 group : SV_GroupID) {
   uint2 input_size;
   scene_depth.GetDimensions(input_size.x, input_size.y);
   const uint2 pixel = id.xy * 4;
   const float2 top = Longest(GetMotion(pixel, input_size), GetMotion(pixel + uint2(2, 0), input_size));
   const float2 bottom = Longest(GetMotion(pixel + uint2(0, 2), input_size), GetMotion(pixel + 2, input_size));
   motions[local.y][local.x] = Longest(top, bottom);
   GroupMemoryBarrierWithGroupSync();

   // The longest of each row, then of the rows
   uint i;
   if (local.x == 0)
   {
      float2 longest = motions[local.y][0];
      for (i = 1; i < 16; i++)
      {
         longest = Longest(longest, motions[local.y][i]);
      }
      motions[local.y][0] = longest;
   }
   GroupMemoryBarrierWithGroupSync();
   if (all(local.xy == 0))
   {
      float2 longest = motions[0][0];
      for (i = 1; i < 16; i++)
      {
         longest = Longest(longest, motions[i][0]);
      }
      tiles[group.xy] = longest;
   }
}
