// DOOM (2016), a UI panel with the last image behind frosted glass. The second hash is the same shader of the game's AMD set.
#include "Includes/LastImage.hlsl"

GAME_TEXTURE(BlurMask, 3)
GAME_TEXTURE(LastImage, 4)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 uv = GetUV(position.xy);
   const float2 offset = SAMPLE_IMPLICIT(BlurMask, uv * float2(16.0, 9.0)).xy * 0.015;
   const float3 sum = SAMPLE_IMPLICIT(LastImage, float2(uv.x + offset.x, uv.y)).rgb + SAMPLE_IMPLICIT(LastImage, float2(uv.x, uv.y + offset.x)).rgb +
      SAMPLE_IMPLICIT(LastImage, float2(uv.x - offset.y, uv.y)).rgb + SAMPLE_IMPLICIT(LastImage, float2(uv.x, uv.y - offset.y)).rgb;
   return GetOutput(sum * 0.25);
}
