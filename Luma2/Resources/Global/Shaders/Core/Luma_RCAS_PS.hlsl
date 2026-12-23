// RCAS sharpening pass drawn by Core's "DrawRCAS()" (e.g. on the SMAA output). The sharpness slider is the knob, and
// RCAS_LIMIT bounds the lobe so bright pixels don't over-sharpen.

#include "Includes/Effects/RCAS.hlsl"

cbuffer SharpenCB : register(b0)
{
   float4 SharpenParams; // (width, height, sharpness[0..1], peak: the top of the source's range)
}

Texture2D<float4> tex0 : register(t0); // SMAA output
Texture2D<float2> dummyMV : register(t1); // unused (dynamicSharpening = false)

float4 sharpen_ps(float4 pos : SV_Position) : SV_Target
{
   int2 p = int2(pos.xy);
   int2 maxPixel = int2((int)SharpenParams.x - 1, (int)SharpenParams.y - 1);
   return RCAS(p, int2(0, 0), maxPixel, SharpenParams.z, tex0, dummyMV, SharpenParams.w, false, (float4)0, false);
}
