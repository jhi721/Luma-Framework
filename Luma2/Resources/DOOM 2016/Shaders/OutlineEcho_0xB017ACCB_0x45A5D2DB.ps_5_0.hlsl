// DOOM (2016), an echo's shape in a color, widened by the outline's width. The second hash is the same shader of the game's AMD set.
#define OUTLINE_CONSTANTS                       \
   float4 SobelObjectDistance : packoffset(c2); \
   float4 SobelThreshold : packoffset(c3);      \
   float4 SobelScanFrequency : packoffset(c4);  \
   float4 SobelOpacity : packoffset(c5);        \
   float4 SobelScanSpeed : packoffset(c6);      \
   float4 Color : packoffset(c7);               \
   float4 SobelEchoScanAlpha : packoffset(c8);
#include "Includes/Outline.hlsl"

GAME_TEXTURE(Mask, 2)
GAME_TEXTURE(SceneDepth, 3)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 uv = GetSceneUV(position.xy);
   const float2 offset = GetOutlineOffset(GetDistanceFade(SobelObjectDistance.x, SobelObjectDistance.y) * SobelThreshold.x);
   const float3 depths = float3(DecodeMaskDepth(SAMPLE_IMPLICIT(Mask, uv + float2(-0.7, 1.0) * offset)), DecodeMaskDepth(SAMPLE_IMPLICIT(Mask, uv + float2(-0.7, -1.0) * offset)),
      DecodeMaskDepth(SAMPLE_IMPLICIT(Mask, uv + float2(offset.x, 0.0))));
   float depth = 1.0;
   [unroll] for (int i = 0; i < 3; i++)
   {
      depth = depths[i] > 0.0 ? min(depth, depths[i]) : depth;
   }
   if (depth - SAMPLE(SceneDepth, GetTargetUV(position.xy)).x > 1e-5)
      discard;
   // The game also computes a scan pattern, which it doesn't use
   return LimitToScene(Color);
}
