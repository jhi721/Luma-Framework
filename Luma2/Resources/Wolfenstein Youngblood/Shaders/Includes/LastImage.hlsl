// Wolfenstein: Youngblood, the UI that shows the tonemapped image: blurred panels, and with DEPTH_CULLED 1 "guipostprocesseddepthculled". As the
// game's, but the image comes to the UI's white. The final pass scales the scene by game / UI paper white and takes the UI as it is, so a plain copy
// would have the wrong brightness. The UI's target clips it at 1.
#ifndef YOUNGBLOOD_LAST_IMAGE_HLSL
#define YOUNGBLOOD_LAST_IMAGE_HLSL

#include "Includes/Common.hlsl"

#if !DEPTH_CULLED // It has other view constants
cbuffer _viewUniforms_ubo : register(b0, space0)
{
   float4 PositionToViewTexture : packoffset(c4); // 1 / size, as xy and as zw
   float4 ResolutionScale : packoffset(c5);
}

float2 GetUV(float2 pixel)
{
   return pixel * PositionToViewTexture.xy * ResolutionScale.xy;
}
#endif

cbuffer _surfaceUniforms_ubo : register(b0, space2)
{
   float4 AlphaBlendingMode;
}

GAME_TEXTURE(AlphaBlendMask, 2, 1)

// Modes 1 and 4 write nearly no alpha, which adds the color to what is there. 2 is opaque, 3 and 4 premultiply.
float4 ApplyAlphaBlendingMode(float3 color, float alpha)
{
   const float mode = AlphaBlendingMode.x;
   if (mode == 3.0 || mode == 4.0)
   {
      alpha = saturate(alpha);
      color *= alpha;
   }
   if (mode == 1.0 || mode == 4.0)
   {
      alpha = 1e-4;
   }
   else if (mode == 2.0)
   {
      alpha = 1.0;
   }
   return float4(color, alpha);
}

// The image is opaque, so the mask's alpha is the panel's
float4 GetOutput(float3 canvas, float2 maskUV)
{
   return ApplyAlphaBlendingMode(saturate(canvas * GetSceneWhite()), SAMPLE_IMPLICIT(AlphaBlendMask, maskUV).a);
}

#endif // YOUNGBLOOD_LAST_IMAGE_HLSL
