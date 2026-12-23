// The exposure of the upscalers (DLSS, FSR and XeSS): the multiplier the tonemap applies to the scene they read, before its curve
// (see "Includes/Tonemap.hlsl"), user's "Exposure" included. The tint, vignette and bloom that follow it are the grade's or per pixel.

#include "Includes/Common.hlsl"

// The luminance measure's, copied (Main.cpp "MeasureLuminance")
cbuffer HDR_PARAMS : register(b10)
{
   float4 HDRParams[3];
}

#define KeyValue HDRParams[2].w

StructuredBuffer<float> LuminanceOutput : register(t0); // [0] = adapted log2 luminance, this frame's
RWTexture2D<float> OutExposure : register(u0);

[numthreads(1, 1, 1)] void main() {
   // Without a buffer (it has no elements then) or a valid value, only the user's exposure is left
   uint elements, stride;
   LuminanceOutput.GetDimensions(elements, stride);
   const float log_luminance = LuminanceOutput[0];
   const float game_exposure = KeyValue / (exp2(log_luminance) + 6.103515625e-05);
   // Ordered comparisons reject NaN too
   const bool valid = elements > 0 && abs(log_luminance) <= FLT_MAX && game_exposure > 0.0 && game_exposure <= FLT_MAX;
   // Never 0, which the upscalers divide by
   OutExposure[uint2(0, 0)] = clamp((valid ? game_exposure : 1.0) * LumaSettings.GameSettings.Exposure, 1e-5, 65504.0);
}
