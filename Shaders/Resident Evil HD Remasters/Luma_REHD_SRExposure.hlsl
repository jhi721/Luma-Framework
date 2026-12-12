// The upscalers' exposure (FSR-Best-Practices FIN-4, F4-1; DLSS-Best-Practices EXP-1; XeSS's exposure scale): the multiplier
// applied after the upscaler to the scene it reads, CBHDRFactor.y at the inner clip times the Exposure slider, into a 1x1 texture.
// Runs at the inner clip (main.cpp) with its PS cb4 at CS b4; the upscaler runs before the clip, so it reads the frame before's.

#include "Includes/Common.hlsl"

cbuffer cb4 : register(b4)
{
   float4 cb4[236]; // The D3D9 PS constants, c<N> at cb4[N + 8]: CBHDRFactor (c1) at 9
}

RWTexture2D<float> exposure : register(u0);

[numthreads(1, 1, 1)] void main() {
   const float value = cb4[9].y * LumaSettings.GameSettings.Exposure;
   // FSR divides by it: 0 (the Exposure slider at 0), NaN or Inf would turn its output to NaN
   exposure[uint2(0, 0)] = IsFinitePositive(value) ? value : 1.0;
}
