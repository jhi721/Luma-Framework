// DOOM (2016), the exposure of the upscalers: the multiplier the tonemap applies to the scene they read (see "Includes/TonemapPass.hlsl"),
// the user's "Exposure" included. The bloom and the vignette next to it aren't one number for the frame.
#include "Includes/Common.hlsl"

cbuffer ExposureInputs : register(b0)
{
   float4 Multiplier; // x: the tonemap's constants
}

Texture2D<float> AutoExposure : register(t0); // 2x2, all the same
RWTexture2D<float> Exposure : register(u0);

[numthreads(1, 1, 1)] void main() {
   const float exposure = AutoExposure.Load(int3(0, 0, 0)) * Multiplier.x * LumaSettings.GameSettings.Exposure;
   // Never 0, which the upscalers divide by. NaN becomes 1.
   Exposure[uint2(0, 0)] = exposure >= 0.0 ? clamp(exposure, 1e-5, 65504.0) : 1.0;
}
