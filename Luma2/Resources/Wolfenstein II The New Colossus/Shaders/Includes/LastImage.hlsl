// Wolfenstein II, the UI that shows the tonemapped image: blurred panels. As the game's, but the image comes to the UI's white. The final pass
// scales the scene by game / UI paper white and takes the UI as it is, so a plain copy would have the wrong brightness. The UI's target clips it at 1.
#ifndef WOLFENSTEIN_II_LAST_IMAGE_HLSL
#define WOLFENSTEIN_II_LAST_IMAGE_HLSL

#include "Includes/Common.hlsl"

cbuffer _viewUniforms_ubo : register(b0, space0)
{
   float4 PositionToViewTexture : packoffset(c4); // 1 / size, as xy and as zw
   float4 ResolutionScale : packoffset(c5);
}

cbuffer _surfaceUniforms_ubo : register(b0, space2)
{
   float4 AlphaBlendingMode;
}

float2 GetUV(float2 pixel)
{
   return pixel * PositionToViewTexture.xy * ResolutionScale.xy;
}

// The image is opaque. Modes 1 and 4 write nearly no alpha, which adds it to what is there.
float4 GetOutput(float3 canvas)
{
   const bool isAdded = AlphaBlendingMode.x == 1.0 || AlphaBlendingMode.x == 4.0;
   return float4(saturate(canvas * GetSceneWhite()), isAdded ? 1e-4 : 1.0);
}

#endif // WOLFENSTEIN_II_LAST_IMAGE_HLSL
