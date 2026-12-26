// DOOM (2016), the UI's magnifier, a lens over the last image. The second hash is the same shader of the game's AMD set.
#define MAGNIFIER 1
#include "Includes/LastImage.hlsl"

GAME_TEXTURE(MagnificationMask, 3)
GAME_TEXTURE(LastImage, 4)
GAME_TEXTURE(MagnificationDots, 5)

float4 main(
   [[vk::location(2)]] float4 lensAndRedUV : TEXCOORD0,
   [[vk::location(0)]] float4 tint : COLOR0,
   [[vk::location(3)]] float4 greenAndBlueUV : TEXCOORD1,
   [[vk::location(4)]] float4 dotsUVAndIntensity : TEXCOORD2) : SV_Target0
{
   float mask = SAMPLE_IMPLICIT(MagnificationMask, lensAndRedUV.xy).x;
   mask = saturate(mask - (1.0 - smoothstep(0.0, 1.0, tint.w)));
   const float alpha = smoothstep(0.0, 0.2, mask);
   const float2 distortion = normalize(lensAndRedUV.xy * 2.0 - 1.0) * pow(1.0 - mask, 30.0) * 0.1;

   float3 color;
   color.r = SAMPLE_IMPLICIT(LastImage, (lensAndRedUV.zw + distortion) * ResolutionScale.xy).r;
   color.g = SAMPLE_IMPLICIT(LastImage, (greenAndBlueUV.xy + distortion * 1.5) * ResolutionScale.xy).g;
   color.b = SAMPLE_IMPLICIT(LastImage, (greenAndBlueUV.zw + distortion * 3.0) * ResolutionScale.xy).b;
   color *= tint.rgb * dotsUVAndIntensity.z;
   color *= SAMPLE_IMPLICIT(MagnificationDots, dotsUVAndIntensity.xy + distortion * 5.0).rgb;
   color *= 2.0 - alpha;
   return float4(color * GetSceneWhite() * alpha, alpha);
}
