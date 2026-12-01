// Mass Effect (2007) HDR bloom pyramid (Core's "DrawBloom"). Its input is the compositing pass's scene (PS t0 of the
// uber or the DOFAndBloom blend), Karis averaged: fp16 linear, before the glow, so no gamma decode. A threshold of 1
// matches the game's bright-pass, and the knee is half of it.

// clang-format off
#include "Includes/Common.hlsl" // game-local: pulls GameCBuffers (LumaSettings) before the shared includes
// clang-format on

// Macros, so a runtime cbuffer value works (as in BioShock). main.cpp binds b13 before "DrawBloom", which owns b11.
#define LUMA_BLOOM_THRESHOLD max(0.0, LumaSettings.GameSettings.BloomThreshold)
#define LUMA_BLOOM_SOFT_KNEE (LUMA_BLOOM_THRESHOLD * 0.5)

// Vanilla's shape, not the shared "quadratic_threshold": the gather keeps the whole sample past the threshold, the
// quadratic only the excess, which measured 6x too dim at 1.2 and 2x at 2.0. The knee is one-sided, on the weight,
// starting at the threshold.
float3 me1_bloom_threshold(float3 color)
{
   const float br = max(color.r, max(color.g, color.b));
   const float k = max(1e-6, LUMA_BLOOM_SOFT_KNEE);
   const float t = LUMA_BLOOM_THRESHOLD;
   return color * saturate((br - t) * rcp(k));
}
#define LUMA_BLOOM_THRESHOLD_FUNCTION(color) me1_bloom_threshold(color)

#include "../Includes/Bloom.hlsl"
