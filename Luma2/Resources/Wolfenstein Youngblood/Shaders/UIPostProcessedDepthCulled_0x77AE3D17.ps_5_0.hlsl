// Wolfenstein: Youngblood, "guipostprocesseddepthculled", UI that shows the tonemapped image where the scene is near. All of the game's sets have this one.
#define DEPTH_CULLED 1
#include "Includes/LastImage.hlsl"

cbuffer _viewUniforms_ubo : register(b0, space0)
{
   // xy: the canvas' scale, 1 / zw: the depth's. The game has the scene's in both, as zw is 1 / xy. Main.cpp sets xy to 1 after an upscaler.
   float4 ResolutionScale : packoffset(c4);
   float4 ProjectionMatrixZ : packoffset(c5);
   float4 UIMultiplier : packoffset(c6);
}

GAME_TEXTURE(ViewDepthMap, 0, 1)
GAME_TEXTURE(LastImage, 1, 1)

float4 main([[vk::location(2)]] float4 uv : TEXCOORD2, [[vk::location(0)]] float4 color : COLOR0) : SV_Target0
{
   const float3 canvas = SAMPLE_IMPLICIT(LastImage, uv.xy * ResolutionScale.xy).rgb;
   const float depth = SAMPLE(ViewDepthMap, uv.xy / ResolutionScale.zw).x;
   const float linearDepth = ProjectionMatrixZ.w / (depth + ProjectionMatrixZ.z) * 0.1;
   const float alpha = (linearDepth < 0.5 ? color.a : 0.0) * SAMPLE_IMPLICIT(AlphaBlendMask, uv.zw).a;
   return ApplyAlphaBlendingMode(saturate(canvas * GetSceneWhite() * color.rgb) * alpha * UIMultiplier.x, alpha);
}
