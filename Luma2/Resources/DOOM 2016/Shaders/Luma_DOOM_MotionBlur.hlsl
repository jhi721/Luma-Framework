// DOOM (2016), the game's motion blur drawn by Luma, from its 16 bit scene to another 16 bit image and to the game's target, for what else
// reads that. The game draws it twice: along the largest vector of each tile, then once more on the result. SAMPLES: 12, 8 or 4, as the
// game's three qualities. As a pixel and as a compute shader, as the game has it.
#include "Includes/Scene.hlsl"

// The game's
cbuffer MotionBlurInputs : register(b0)
{
   float4 RenderPositionToViewTexture; // Bias, scale (1 / size)
   float4 BlurStep; // Dither (0 or 1, low quality), the vectors' scale (smaller in one of the passes), enabled
   float4 ClampToEdgeThreshold; // The largest UV
}

Texture2D<float2> TileMap : register(t1); // The largest vector of the tile, in UV
Texture2D<float3> SceneMap : register(t2);
Texture2D<float2> VelocityDepthMap : register(t3); // 1 / the length of the vector, view depth
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);

// How much of a tap at "distance" the pixel gets: if the nearer one of the two moves that far, or both do
float GetWeight(float distance, float2 center, float2 tap)
{
   const float2 nearer = saturate(1.0 + float2(center.y - tap.y, tap.y - center.y));
   const float2 reach = 1.0 - distance * float2(tap.x, center.x);
   const float2 sharp = saturate(reach + 0.95);
   return dot(nearer, saturate(reach)) + sharp.x * sharp.y * 2.0;
}

float4 GetBlurred(float2 uv, uint2 pixel)
{
   float2 blurVector = TileMap.SampleLevel(LinearSampler, uv, 0.0);
   float3 color = SceneMap.SampleLevel(LinearSampler, uv, 0.0);
   const float2 texel = RenderPositionToViewTexture.zw;
   [branch] if (dot(blurVector, blurVector) > dot(texel, texel) && BlurStep.z == 1.0)
   {
      blurVector *= BlurStep.y;
      const float2 center = VelocityDepthMap.SampleLevel(PointSampler, uv, 0.0);
      const float2 tapStep = blurVector * (1.0 / (SAMPLES - 1.0)) * 2.0;
      float2 start = uv - blurVector;
#if SAMPLES == 4
      if (BlurStep.x == 1.0)
      {
         const float2 checker = float2(pixel & 1) * 2.0 - 1.0;
         start += blurVector * (checker.x * checker.y * 0.15);
      }
#endif
      const float blurLength = length(blurVector);
      const float distanceStep = blurLength * (1.0 / (SAMPLES - 1.0)) * 2.0;
      float weights = 1.0;
      [unroll] for (uint i = 0; i < SAMPLES; i++)
      {
         const float2 tapUV = clamp(start + tapStep * i, 0.0, ClampToEdgeThreshold.xy);
         // The dither isn't in the distance
         const float weight = GetWeight(abs(distanceStep * i - blurLength), center, VelocityDepthMap.SampleLevel(PointSampler, tapUV, 0.0));
         color += SceneMap.SampleLevel(LinearSampler, tapUV, 0.0) * weight;
         weights += weight;
      }
      color /= weights;
   }
   return SanitizeScene(color);
}

void blur_ps(float4 position : SV_Position, out float4 scene : SV_Target0, out float4 gameScene : SV_Target1)
{
   scene = GetBlurred(position.xy * RenderPositionToViewTexture.zw + RenderPositionToViewTexture.xy, uint2(position.xy));
   gameScene = scene;
}

[[vk::image_format("rgba16f")]] RWTexture2D<float4> Scene : register(u0);
[[vk::image_format("unknown")]] RWTexture2D<float4> GameScene : register(u1); // R11G11B10_FLOAT, or R16G16B16A16_FLOAT upgraded

[numthreads(8, 8, 1)] void blur_cs(uint3 id : SV_DispatchThreadID) {
   const float4 scene = GetBlurred((id.xy + 0.5) * RenderPositionToViewTexture.zw, id.xy);
   Scene[id.xy] = scene;
   GameScene[id.xy] = scene;
}
