#pragma once

#include <cstdint>
#include <span>

namespace Luma::Effects::Bloom {
inline constexpr uint32_t MAX_MIPS = 14;

struct Params
{
   uint32_t mip_count = 6; // Clamped to the available levels, stopping at 1x1
   float sigma = 1.5f; // Gaussian standard deviation in source texels, 0.25 to 16
   std::span<const float> sigmas; // Optional per-level overrides, starting with the widest image
   float threshold = 1.f;
   float soft_knee = 1.f;
   // The bright pass, a custom shader of the game's in place of Core's: a file defining LUMA_BLOOM_THRESHOLD_FUNCTION, then including
   // "Core/Luma_Bloom.hlsl", with the entry bloom_prefilter_ps. The game's own b0 to b11 stay bound for it.
   uint64_t prefilter_shader = 0;
   bool karis = false;
   float filter_radius = 1.f; // Tent radius in source texels
   float scatter = 0.5f; // Fraction contributed by the next coarser level
   uint32_t output_level = 0; // Where the upsampling stops: a coarser one than the widest is a softer, cheaper result
   float scale = 0.5f; // First level (0, 1] relative to the source. Draw covers the whole target.
   float intensity = 1.f; // Draw only
   bool lerp = false; // Interpolate scene to bloom instead of adding it
};
} // namespace Luma::Effects::Bloom
