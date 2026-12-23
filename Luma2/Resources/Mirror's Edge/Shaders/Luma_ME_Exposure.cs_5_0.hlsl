// The upscalers' exposure: the multiplier TdToneMapping applies to the scene they read, before its curve, user's "Exposure" included.
// The adaptation is last frame's: the game writes this frame's after the upscaler.

#include "Includes/Common.hlsl"

Texture2D<float4> ExposureTexture : register(t0); // TdToneMapping's t3: 1x1 unorm, exposure / 64
RWTexture2D<float> OutExposure : register(u0);

[numthreads(1, 1, 1)] void main() {
   // Unbound (no tonemap yet, or GammaCorrection grades the frame) it reads 0: only the user's exposure is left
   const float game_exposure = ExposureTexture.Load(int3(0, 0, 0)).x * 64.0;
   // Never 0, which the upscalers divide by
   OutExposure[uint2(0, 0)] = clamp((game_exposure > 0.0 ? game_exposure : 1.0) * LumaSettings.GameSettings.Exposure, 1e-5, 65504.0);
}
