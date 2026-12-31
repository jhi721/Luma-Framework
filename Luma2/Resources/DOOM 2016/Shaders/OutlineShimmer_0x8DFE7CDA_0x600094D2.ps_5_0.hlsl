// DOOM (2016), an object's shape with a moving pattern, moved by the outline's width. The second hash is the same shader of the game's AMD set.
#define OUTLINE_CONSTANTS                       \
   float4 SobelObjectDistance : packoffset(c2); \
   float4 SobelThreshold : packoffset(c3);      \
   float4 Tiling : packoffset(c4);              \
   float4 Color : packoffset(c5);
#include "Includes/Outline.hlsl"

cbuffer freqLow_ubo : register(b1)
{
   float4 Time : packoffset(c0);
}

GAME_TEXTURE(Mask, 2)
GAME_TEXTURE(Pattern, 3)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 offset = GetOutlineOffset(GetDistanceFade(SobelObjectDistance.x, SobelObjectDistance.y) * SobelThreshold.x);
   const float mask = SAMPLE_IMPLICIT(Mask, GetSceneUV(position.xy) + float2(-0.7, 1.0) * offset).x;
   // The game reads the pattern at "GetTargetUV", which made it twice as large on screen at 50%
   return LimitToScene(SAMPLE_IMPLICIT(Pattern, GetSceneUV(position.xy) * Tiling.xy + Time.x * Tiling.zw) * mask * Color);
}
