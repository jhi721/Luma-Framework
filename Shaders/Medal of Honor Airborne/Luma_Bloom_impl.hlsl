// Medal of Honor: Airborne HDR bloom pyramid (Core's "DrawBloom"). Its input is the grade's scene texture (PS t0): fp16
// linear, before the glow, so no gamma decode. A threshold of 1 matches the game's bright-pass (the scene peaks around
// 3.9), and the knee is half of it.

// clang-format off
#include "Includes/Common.hlsl" // game-local: pulls GameCBuffers (LumaSettings) before the shared includes
// clang-format on

// A macro, so a runtime cbuffer value works (as in BioShock). main.cpp binds b13 (LumaSettings) before "DrawBloom", which
// owns b11.
#define LUMA_BLOOM_THRESHOLD max(0.0, LumaSettings.GameSettings.BloomThreshold)

// Vanilla's shape, not the shared "quadratic_threshold": the gather keeps the whole sample once a channel passes the
// threshold, the quadratic only the excess, which measured 6x too dim at 1.2 and 2x at 2.0, the band where nearly every
// glowing pixel lives when the scene tops out at 3.9.
// The knee is on the weight, not the color: vanilla's hard step was affordable for a dithered quarter res gather, but
// not here, with no native TAA to hide the flicker of a surface drifting across the threshold. It's one-sided, starting
// at the threshold: vanilla's bright-pass is a "ge" against a literal, so nothing below it contributes, and a centered
// ramp would invent glow across the whole band underneath (the MELE and Burnout shape).
float3 moha_bloom_threshold(float3 color)
{
   const float br = max(color.r, max(color.g, color.b));
   const float t = LUMA_BLOOM_THRESHOLD;
   return color * saturate((br - t) * rcp(max(1e-6, t * 0.5)));
}
#define LUMA_BLOOM_THRESHOLD_FUNCTION(color) moha_bloom_threshold(color)

#include "../Includes/Bloom.hlsl"
