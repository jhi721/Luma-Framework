// DOOM (2016), a vision's shape with a scan and a dither pattern, moved by the outline's width. The second hash is the same shader of the game's AMD set.
#define OUTLINE_CONSTANTS                       \
   float4 SobelObjectDistance : packoffset(c2); \
   float4 SobelThreshold : packoffset(c3);      \
   float4 Color : packoffset(c4);
#include "Includes/Outline.hlsl"

cbuffer freqLow_ubo : register(b1)
{
   float4 Time : packoffset(c0);
}

GAME_TEXTURE(Mask, 2)
GAME_TEXTURE(SceneDepth, 3)
GAME_TEXTURE(Scan, 4)
GAME_TEXTURE(Dither, 5)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 uv = GetSceneUV(position.xy);
   const float2 offset = GetOutlineOffset(GetDistanceFade(SobelObjectDistance.x, SobelObjectDistance.y) * SobelThreshold.x);
   const float mask = SAMPLE_IMPLICIT(Mask, uv + float2(-0.5, 1.0) * offset).x;
   const float outline = 0.1 * GetDifference(mask, SAMPLE_IMPLICIT(Mask, uv + float2(-0.5, -1.0) * offset).x, SAMPLE_IMPLICIT(Mask, uv + float2(offset.x, 0.0)).x);
   const float scan = gamma_sRGB_to_linear1(SAMPLE_IMPLICIT(Scan, float2(0.0, sin(Time.x * 1.2) * 3.0) + uv * 0.5).x, GCT_NONE);
   const float dither = gamma_sRGB_to_linear1(SAMPLE_IMPLICIT(Dither, uv * 50.0).z, GCT_NONE);

   const float depth = SAMPLE(SceneDepth, GetTargetUV(position.xy)).x;
   clip(depth - position.z - 0.3);
   const float range = abs(1.0 - depth * depth * depth * depth);
   const float falloff = saturate(range * min(max(0.25, range * 5.0), 0.3));

   float strength = lerp(falloff * falloff * falloff, dither * falloff * 3.0, falloff * falloff);
   strength += falloff * falloff + scan * 0.01 + scan * falloff * dither * 80.0 + outline * 2.0;
   return LimitToScene(float4(Color.rgb * (mask * strength), mask * falloff));
}
