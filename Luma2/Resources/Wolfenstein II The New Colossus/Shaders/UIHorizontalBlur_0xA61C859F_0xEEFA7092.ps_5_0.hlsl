// Wolfenstein II, a UI panel with the tonemapped image blurred in 15 horizontal taps. The hashes are the same shader of the game's sets.
#include "Includes/LastImage.hlsl"

GAME_TEXTURE(LastImage, 1, 1)

// clang-format off
static const float Weights[15] = {
   0.061650, 0.063728, 0.065541, 0.067062, 0.068270,
   0.069146, 0.069677, 0.069855, 0.069677, 0.069146,
   0.068270, 0.067062, 0.065541, 0.063728, 0.061650
};
// clang-format on

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float2 uv = GetUV(position.xy);
   const float texel = PositionToViewTexture.z * ResolutionScale.x;
   float3 sum = 0.0;
   [unroll] for (int x = -7; x <= 7; x++)
   {
      sum += max(SAMPLE(LastImage, uv + float2(texel * x, 0.0)).rgb, 0.0) * Weights[x + 7];
   }
   return GetOutput(sum);
}
