// Mass Effect 2 (2010) HDR bloom pyramid (Core's "DrawBloom"). Its input is the uber's scene (PS t0), Karis averaged:
// fp16 linear, before the glow. As in ME1 2007, a threshold of 1 matches the game's bright-pass, and the knee is half
// of it.

// clang-format off
#include "Includes/Common.hlsl" // game-local: pulls GameCBuffers (LumaSettings) before the shared includes
// clang-format on

// Macros, so a runtime cbuffer value works (as in BioShock). main.cpp binds b13 (LumaSettings) before "DrawBloom",
// which owns b11.
#define LUMA_BLOOM_THRESHOLD max(0.0, LumaSettings.GameSettings.BloomThreshold)
#define LUMA_BLOOM_SOFT_KNEE (LUMA_BLOOM_THRESHOLD * 0.5)

// Vanilla's shape, not the shared "quadratic_threshold": the gather keeps the whole sample once a channel passes, and
// keeping only the excess measured 6x too dim at 1.2. The knee is one-sided, on the weight, starting at the threshold.
float3 me2_bloom_threshold(float3 color)
{
   const float br = max(color.r, max(color.g, color.b));
   const float k = max(1e-6, LUMA_BLOOM_SOFT_KNEE);
   const float t = LUMA_BLOOM_THRESHOLD;
   return color * saturate((br - t) * rcp(k));
}
#define LUMA_BLOOM_THRESHOLD_FUNCTION(color) me2_bloom_threshold(color)

#include "../Includes/Bloom.hlsl"
