// DOOM (2016), the UI that shows the last frame's canvas: blurred panels and the magnifier. As the game's, but its image comes to the UI's
// white. The final pass scales the scene by game / UI paper white and takes the UI as it is, so a plain copy had the wrong brightness.
#ifndef DOOM_2016_LAST_IMAGE_HLSL
#define DOOM_2016_LAST_IMAGE_HLSL

#include "Includes/Common.hlsl"

#ifndef MAGNIFIER
#define MAGNIFIER 0
#endif

#if !MAGNIFIER
cbuffer freqHigh_ubo : register(b1)
{
   float4 PositionToViewTexture : packoffset(c0); // Offset, 1 / size
   float4 AlphaBlendingMode : packoffset(c1);
}
#endif

cbuffer freqLow_ubo : register(b2)
{
   float4 ResolutionScale : packoffset(c0);
}

#define SAMPLE_IMPLICIT(name, uv) name.Sample(name##_sampler, uv)

#if !MAGNIFIER
float2 GetUV(float2 pixel)
{
   return (pixel * PositionToViewTexture.zw + PositionToViewTexture.xy) * ResolutionScale.xy;
}

// The image is opaque. Modes 1 and 4 write nearly no alpha, which adds it to what is there.
float4 GetOutput(float3 canvas)
{
   const bool isAdded = AlphaBlendingMode.x == 1.0 || AlphaBlendingMode.x == 4.0;
   return float4(canvas * GetSceneWhite(), isAdded ? 1e-4 : 1.0);
}
#endif

#endif // DOOM_2016_LAST_IMAGE_HLSL
