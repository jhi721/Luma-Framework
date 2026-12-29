#pragma once
#include <utility>

#include "Effects/XeGTAO/XeGTAO.hpp"

namespace Luma::Effects::XeGTAO {
void SetEnabled(bool value);
bool IsEnabled();
void RegisterResources();
void RegisterShaders();
inline constexpr uint32_t DEPTH_MIPS = 5; // Of the prefiltered depth

struct Constants
{
   std::array<float, 2> pixel_size, mul, add;
   float clip_near, clip_far;
   float radius, scale, falloff, power;
   float beta, distribution, compensation;
   uint32_t noise_index, linear_depth, reversed;
   float slices, gtvbao_thickness;
   float near_radius_depth, near_radius;
   float history_deviations = 1.f; // Only the history's pass reads it
   float padding = 0.f;
};

static_assert(sizeof(Constants) == 96);

// The same with what the history's pass reads after it
struct TemporalPassConstants
{
   Constants module;
   std::array<float, 12> view_to_previous;
   std::array<float, 2> previous_mul;
   float history_weight; // 0 restarts the history, whatever its texture holds
   uint32_t has_motion;
   std::array<float, 2> previous_scale; // The last frame's size / this one's
   std::array<float, 2> padding;
};

static_assert(sizeof(TemporalPassConstants) == 176);

// Only the slices differ: the steps change how strong the occlusion is, and a game's radius and power are fitted to its own one
constexpr float GetSlices(Mode mode, Quality quality, bool has_history)
{
   const float level = float(quality);
   if (mode == Mode::GTVBAO)
      return has_history ? 3 + level : 4 + 2 * level;
   return has_history ? 4 + 2 * level : 4 + 3 * level;
}

inline bool Valid(const Params& p)
{
   return p.width >= 16 && p.height >= 16 && p.width <= 16384 && p.height <= 16384 && p.ndc_to_view_mul[0] != 0 && p.ndc_to_view_mul[1] != 0 &&
      (p.depth_unpack == DepthUnpack::Linear || (p.clip_near > 0 && p.clip_far > p.clip_near)) &&
      p.effect_radius > 0 && p.radius_multiplier > 0 && p.falloff_range > 0 && p.denoise_blur_beta > 0 && p.sample_distribution_power > 0 && p.gtvbao_thickness > 0 &&
      (p.near_radius_depth <= 0 || p.near_radius > 0) && p.quality <= Quality::Ultra;
}

inline bool Valid(const Temporal& t)
{
   return t.history_weight >= 0 && t.history_weight < 1 && t.history_deviations > 0 && (t.reset || (t.previous_ndc_to_view_mul[0] != 0 && t.previous_ndc_to_view_mul[1] != 0));
}

inline Constants Parameters(const Params& p, bool has_history = false)
{
   return {{1.f / p.width, 1.f / p.height}, p.ndc_to_view_mul, p.ndc_to_view_add, p.clip_near, p.clip_far, p.effect_radius, p.radius_multiplier, p.falloff_range, p.final_value_power, p.denoise_blur_beta, p.sample_distribution_power, p.thin_occluder_compensation, p.noise_index, p.depth_unpack == DepthUnpack::Linear, p.reversed_depth, GetSlices(p.mode, p.quality, has_history), p.gtvbao_thickness, p.near_radius_depth, p.near_radius};
}

inline std::array<uint16_t, 4096> HilbertLut()
{
   // Mirror HilbertIndex in XeGTAO.hlsl. Only the low six bits of each coordinate affect the R2/R3 sequence.
   std::array<uint16_t, 4096> result = {};
   for (unsigned i = 0; i < result.size(); ++i)
   {
      unsigned x = i % 64, y = i / 64, index = 0;
      for (unsigned level = 32; level; level /= 2)
      {
         unsigned rx = (x & level) != 0, ry = (y & level) != 0;
         index += level * level * ((3 * rx) ^ ry);
         if (!ry)
         {
            if (rx)
            {
               x = 63 - x;
               y = 63 - y;
            }
            std::swap(x, y);
         }
      }
      result[i] = uint16_t(index);
   }
   return result;
}

inline bool HasOtherSize(const Params& p, const Temporal& t)
{
   return t.previous_size[0] != 0 && t.previous_size[1] != 0 && (t.previous_size[0] != p.width || t.previous_size[1] != p.height);
}

// `restarts`: also if the history's textures are new
inline TemporalPassConstants TemporalParameters(const Params& p, const Temporal& t, bool has_motion, bool restarts)
{
   Constants module = Parameters(p, true);
   module.history_deviations = t.history_deviations;
   const std::array<float, 2> previous_scale = HasOtherSize(p, t) ? std::array{float(t.previous_size[0]) / float(p.width), float(t.previous_size[1]) / float(p.height)} : std::array{1.f, 1.f};
   return {module, t.view_to_previous, t.previous_ndc_to_view_mul, restarts ? 0 : t.history_weight, has_motion, previous_scale, {}};
}

enum Pass : unsigned
{
   Prefilter,
   Main,
   Denoise,
   Final,
   Count
};

std::array<uint64_t, Count> ShadersFor(const Params& p, bool normals);
std::array<uint32_t, 3> Groups(const Params& p, Pass pass);
} // namespace Luma::Effects::XeGTAO
