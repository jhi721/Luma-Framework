// DOOM (2016), an object's shape with electric noise, moved by the outline's width. The second hash is the same shader of the game's AMD set.
#define OUTLINE_CONSTANTS                       \
   float4 SobelObjectDistance : packoffset(c2); \
   float4 SobelThreshold : packoffset(c3);      \
   float4 Tiling : packoffset(c4);              \
   float4 Tiling2 : packoffset(c5);             \
   float4 Color : packoffset(c6);
#include "Includes/Outline.hlsl"

cbuffer freqLow_ubo : register(b1)
{
   float4 Time : packoffset(c0);
}

GAME_TEXTURE(Mask, 2)
GAME_TEXTURE(Noise, 3)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 offset = GetOutlineOffset(GetDistanceFade(SobelObjectDistance.x, SobelObjectDistance.y) * SobelThreshold.x);
   const float mask = SAMPLE_IMPLICIT(Mask, GetSceneUV(position.xy) + float2(-0.7, 1.0) * offset).x;
   // In the output's pixels too: the game's noise got four times as large on screen at 50%
   const float2 noiseUV = (position.xy * 1.5 * RenderPositionToViewTexture.zw + PositionToViewTexture.xy) / abs(PositionToViewTexture.zw) / 32.0;
   const float4 noise = SAMPLE_IMPLICIT(Noise, noiseUV * Tiling.xy + Time.x * Tiling.zw);
   const float electric = SAMPLE_IMPLICIT(Noise, noiseUV * Tiling2.xy + Time.x * Tiling2.zw).x;
   return LimitToScene(Color * mask * (float4(pow(abs(noise.yyy), 4.0), noise.w) * 0.6 + electric * 0.1) * 0.5);
}
