// DOOM (2016), the outline of a target that a weapon locks on, which grows from the top. The second hash is the same shader of the game's AMD set.
#define OUTLINE_CONSTANTS                       \
   float4 SobelObjectDistance : packoffset(c2); \
   float4 SobelThreshold : packoffset(c3);      \
   float4 LockOnRamp : packoffset(c4);          \
   float4 Color : packoffset(c5);
#include "Includes/Outline.hlsl"

GAME_TEXTURE(Mask, 1)
GAME_TEXTURE(SceneDepth, 2)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 uv = GetSceneUV(position.xy);
   const float2 offset = GetOutlineOffset(GetDistanceFade(SobelObjectDistance.x, 3000.0) * SobelThreshold.x);
   const float outline = GetDifference(SAMPLE_IMPLICIT(Mask, uv + float2(-0.7, 1.0) * offset).x, SAMPLE_IMPLICIT(Mask, uv + float2(-0.7, -1.0) * offset).x,
      SAMPLE_IMPLICIT(Mask, uv + float2(offset.x, 0.0)).x);
   clip(SAMPLE(SceneDepth, GetTargetUV(position.xy)).x - position.z - 0.3);
   return LimitToScene(Color * outline * (uv.y <= LockOnRamp.x * 0.4 + 0.3 ? 1.0 : 0.0));
}
