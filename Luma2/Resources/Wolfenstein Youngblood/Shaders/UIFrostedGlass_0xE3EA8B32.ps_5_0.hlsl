// Wolfenstein: Youngblood, a UI panel with the tonemapped image behind frosted glass. All of the game's sets have this one.
#include "Includes/LastImage.hlsl"

GAME_TEXTURE(BlurMask, 1, 1)
GAME_TEXTURE(LastImage, 1, 2)

float4 main(float4 position : SV_Position, [[vk::location(2)]] float4 maskUV : TEXCOORD2) : SV_Target0
{
   const float2 uv = GetUV(position.xy);
   const float2 offset = SAMPLE_IMPLICIT(BlurMask, uv * float2(16.0, 9.0)).xy * 0.015;
   const float3 sum = SAMPLE_IMPLICIT(LastImage, float2(uv.x + offset.x, uv.y)).rgb + SAMPLE_IMPLICIT(LastImage, float2(uv.x, uv.y + offset.x)).rgb +
      SAMPLE_IMPLICIT(LastImage, float2(uv.x - offset.y, uv.y)).rgb + SAMPLE_IMPLICIT(LastImage, float2(uv.x, uv.y - offset.y)).rgb;
   return GetOutput(sum * 0.25, maskUV.xy);
}
