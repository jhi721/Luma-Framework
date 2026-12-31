// DOOM (2016), an object's shape in a color, moved by the outline's width. The second hash is the same shader of the game's AMD set.
#define OUTLINE_CONSTANTS                       \
   float4 SobelObjectDistance : packoffset(c2); \
   float4 SobelThreshold : packoffset(c3);      \
   float4 Color : packoffset(c4);
#include "Includes/Outline.hlsl"

GAME_TEXTURE(Mask, 1)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 offset = GetOutlineOffset(GetDistanceFade(SobelObjectDistance.x, SobelObjectDistance.y) * SobelThreshold.x);
   return LimitToScene(Color * SAMPLE_IMPLICIT(Mask, GetSceneUV(position.xy) + float2(-0.7, 1.0) * offset).x);
}
