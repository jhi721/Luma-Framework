// DOOM (2016), "viewcoloridentity" and "viewcolornormal", copies of an image, as in the loading screen's wipe. The second hash is the same shader of the
// game's AMD set. An image that is R11G11B10_FLOAT in the game reads as alpha 1 there, but upgraded to R16G16B16A16_FLOAT it has an alpha.
#include "Includes/Common.hlsl"

cbuffer freqHigh_ubo : register(b0)
{
   float4 PositionToViewTexture; // Bias, scale
   float4 CopyParams; // Luma's ("LastImageWipe"). x: 1 for such an image, 0 for one whose alpha is real.
}

GAME_TEXTURE(ViewColorMap, 1)

float4 main(float4 position : SV_Position) : SV_Target0
{
   const float4 color = SAMPLE(ViewColorMap, position.xy * PositionToViewTexture.zw + PositionToViewTexture.xy);
   return float4(color.rgb, CopyParams.x > 0.0 ? 1.0 : color.a);
}
