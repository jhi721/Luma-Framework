// DOOM (2016), an outline of a fixed width. The second hash is the same shader of the game's AMD set.
#define OUTLINE_CONSTANTS                  \
   float4 SobelThreshold : packoffset(c2); \
   float4 Color : packoffset(c3);
#include "Includes/Outline.hlsl"

GAME_TEXTURE(Mask, 1)
GAME_TEXTURE(SceneDepth, 2)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 uv = GetSceneUV(position.xy);
   const float2 offset = GetOutlineOffset(1.5);

   float mask[3][3];
   [unroll] for (int y = 0; y < 3; y++)
   {
      [unroll] for (int x = 0; x < 3; x++)
      {
         mask[y][x] = SAMPLE_IMPLICIT(Mask, uv + float2(x - 1, y - 1) * offset).x;
      }
   }
   const float2 sobel = float2(mask[0][0] + 2.0 * mask[1][0] + mask[2][0] - mask[0][2] - 2.0 * mask[1][2] - mask[2][2],
      mask[0][0] + 2.0 * mask[0][1] + mask[0][2] - mask[2][0] - 2.0 * mask[2][1] - mask[2][2]);

   // The mask has a position on screen in its other channels
   const float sourceDepth = SAMPLE(SceneDepth, GetTargetUV(SAMPLE_IMPLICIT(Mask, uv).yw)).x;
   const float depth = SAMPLE(SceneDepth, GetTargetUV(position.xy)).x;
   clip(depth - sourceDepth + 0.5);
   return LimitToScene(float4(Color.rgb * (max(dot(sobel, sobel) - SobelThreshold.x, 0.0) * 0.1), 1.0));
}
