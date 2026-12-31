// DOOM (2016), the outline of what the player can interact with. The second hash is the same shader of the game's AMD set.
#define OUTLINE_CONSTANTS                       \
   float4 SobelObjectDistance : packoffset(c2); \
   float4 SobelThreshold : packoffset(c3);      \
   float4 Color : packoffset(c4);
#include "Includes/Outline.hlsl"

cbuffer freqLow_ubo : register(b1)
{
   float4 RenderMode : packoffset(c0);
}

GAME_TEXTURE(Mask, 2)
GAME_TEXTURE(SceneDepth, 3)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 uv = GetSceneUV(position.xy);
   const float fade = GetDistanceFade(SobelObjectDistance.x, SobelObjectDistance.y);
   const float2 offset = GetOutlineOffset(fade * SobelThreshold.x);

   float isIn[3][3];
   float depth = 1.0;
   [unroll] for (int y = 0; y < 3; y++)
   {
      [unroll] for (int x = 0; x < 3; x++)
      {
         isIn[y][x] = 0.0;
         if (x != 1 || y != 1)
         {
            const float4 mask = SAMPLE_IMPLICIT(Mask, uv + float2(x - 1, y - 1) * offset);
            isIn[y][x] = ceil(mask.x);
            depth = min(depth, DecodeMaskDepth(mask));
         }
      }
   }
   clip(SAMPLE(SceneDepth, GetTargetUV(position.xy)).x - depth);

   const float2 sobel = float2(isIn[0][0] + 2.0 * isIn[1][0] + isIn[2][0] - isIn[0][2] - 2.0 * isIn[1][2] - isIn[2][2],
      isIn[0][0] + 2.0 * isIn[0][1] + isIn[0][2] - isIn[2][0] - 2.0 * isIn[2][1] - isIn[2][2]);
   const float blendScale = RenderMode.x == 0.0 ? 1.0 : 0.1;
   return LimitToScene(float4(Color.rgb * (fade * dot(sobel, sobel) * 0.1), fade) * blendScale);
}
