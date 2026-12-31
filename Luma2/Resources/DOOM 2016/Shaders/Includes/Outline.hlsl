// DOOM (2016), the outlines and glows around objects. As the game's, which draws them before the TAA from a 1024x1024 mask of the object, but
// their width doesn't depend on the resolution scale: the game's is in the scene's pixels, twice as wide on screen at 50%.
#ifndef DOOM_2016_OUTLINE_HLSL
#define DOOM_2016_OUTLINE_HLSL

#include "Includes/Common.hlsl"

// Define "OUTLINE_CONSTANTS" as the shader's own constants before including this file.
cbuffer freqHigh_ubo : register(b0)
{
   float4 RenderPositionToViewTexture : packoffset(c0); // Offset, 1 / the scene's size
   float4 PositionToViewTexture : packoffset(c1); // Offset, 1 / the targets' size, which is the output's
   OUTLINE_CONSTANTS
}

// The scene's R11G11B10_FLOAT kept no negative values, a 16 bit one does, and NaN would spread from it. As Core's "OutputClamp::Floor", which the
// shaders without a replacement get.
float4 LimitToScene(float4 color)
{
   return color >= 0.0 ? min(color, 65024.0) : 0.0;
}

// In the scene, and in the mask
float2 GetSceneUV(float2 pixel)
{
   return pixel * RenderPositionToViewTexture.zw + RenderPositionToViewTexture.xy;
}

// In the targets, of which the scene can be a part
float2 GetTargetUV(float2 pixel)
{
   return pixel * PositionToViewTexture.zw + PositionToViewTexture.xy;
}

// In the mask, from a width in the output's pixels. The game multiplies it by "RenderPositionToViewTexture.zw".
float2 GetOutlineOffset(float width)
{
   return PositionToViewTexture.zw * width;
}

// 1 at the camera, 0 at "maxDistance" and after it
float GetDistanceFade(float squaredDistance, float maxDistance)
{
   return 1.0 - saturate(squaredDistance / (maxDistance * maxDistance));
}

// The mask's depth is inverted
float DecodeMaskDepth(float4 mask)
{
   return 1.0 - dot(mask, float4(1.0, 0.0039215688593685627, 1.53787004819605e-05, 6.03086292016997e-08));
}

// 0 where the three are equal
float GetDifference(float a, float b, float c)
{
   return saturate(abs(a - b) + abs(a - c) + abs(b - c));
}

#endif // DOOM_2016_OUTLINE_HLSL
