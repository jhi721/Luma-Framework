// DOOM (2016), Core's "Luma_RCAS_PS.hlsl" for the game's compute TAA: its queue may not draw
#include "Includes/Effects/RCAS.hlsl"

cbuffer SharpenInputs : register(b0)
{
   float4 SharpenParams; // Size, sharpness, the top of the source's range
}

Texture2D<float4> Source : register(t0);
Texture2D<float2> UnusedMotionVectors : register(t1); // Only read with dynamic sharpening, which is off
RWTexture2D<float4> Target : register(u0);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
   const int2 maxPixel = int2(SharpenParams.xy) - 1;
   if (any(int2(id.xy) > maxPixel))
      return;
   Target[id.xy] = RCAS(int2(id.xy), 0, maxPixel, SharpenParams.z, Source, UnusedMotionVectors, SharpenParams.w);
}
