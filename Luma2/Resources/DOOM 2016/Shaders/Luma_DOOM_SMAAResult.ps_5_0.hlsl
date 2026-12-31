// DOOM (2016), Luma's SMAA, sharpened, to the game's target of its SMAA, which the final pass reads as the canvas
#include "Includes/Common.hlsl"
#include "Includes/Effects/RCAS.hlsl"

cbuffer SMAAResultInputs : register(b0)
{
   float4 Params; // Size, sharpness (0: none), the canvas' peak
   float PackedTarget; // 0/1. Not "PackedCanvas": Core can refuse to upgrade one of the two images only.
}

Texture2D<float4> Canvas : register(t0);
Texture2D<float2> UnusedMotionVectors : register(t1); // Only read with dynamic sharpening, which is off

float4 main(float4 position : SV_Position) : SV_Target0
{
   const uint2 pixel = uint2(position.xy);
   const float3 canvas = RCAS(pixel, 0, int2(Params.xy) - 1, Params.z, Canvas, UnusedMotionVectors, Params.w).rgb;
   return float4(DitherGameCanvas(max(0.0, canvas), pixel, PackedTarget), 1.0);
}
