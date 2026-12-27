#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

#include "Common/Math.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

// What the game's TAA draw tells about its frame, from its two constant buffers alone
namespace Doom {
using Luma::Math::float2;
using Luma::Math::float4;

struct TaaHighFrequency
{
   float4 tex_size; // Of the targets: size, 1 / size
   std::array<float4, 3> previous_view_projection; // Rows W, X and Y, to UV
   float4 render_position_to_view_texture;
   float4 downsample_type;
   std::array<float4, 2> filter_weights_0_1; // The sharpening kernel, its last one is in filter_weights_2
   std::array<float4, 2> filter_weights_3_4; // The low pass one, by rows from the top left, its last one is in filter_weights_5
   float4 filter_weights_2;
   float4 filter_weights_5;
   float4 previous_tex_size;
   float4 motion_blur_parms;
};

struct TaaLowFrequency
{
   float4 projection_matrix_z;
   float4 frustum_top_left; // The view's corners at a depth of 1, without the jitter. w is another value.
   float4 frustum_top_right;
   float4 resolution_scale; // Scale, 1 / scale
   float4 frustum_bottom_left;
   float4 frustum_bottom_right;
   float4 view_origin;
};

// "Luma_DOOM_SRInputs.hlsl"'s constant buffer
struct TaaInputs
{
   TaaHighFrequency high;
   TaaLowFrequency low;
   float4 previous_origin; // GetPreviousOrigin
   float reactive_scale = 1.f;
   float reactive_threshold = 0.f;
   float reactive_change = 0.f;
   float has_reactivity = 0.f; // 1 with the previous frame's
};

static_assert(sizeof(TaaHighFrequency) == 14 * 16 && sizeof(TaaLowFrequency) == 7 * 16 && sizeof(TaaInputs) == 23 * 16);

// The view's origin through the previous view projection's rows. In doubles: its terms are far larger than what is left of them.
constexpr float4 GetPreviousOrigin(const TaaHighFrequency& high, const TaaLowFrequency& low)
{
   const auto project = [&origin = low.view_origin](const float4& row) { return float(double(origin.x) * row.x + double(origin.y) * row.y + double(origin.z) * row.z + row.w); };
   return {project(high.previous_view_projection[0]), project(high.previous_view_projection[1]), project(high.previous_view_projection[2])};
}

constexpr uint32_t JITTER_PHASES = 8;

// How far the image is moved, in rendered pixels, y down
constexpr float2 GetJitter(uint32_t phase)
{
   return {-Luma::Effects::SR::HaltonSequence(phase, 3), Luma::Effects::SR::HaltonSequence(phase, 2)};
}

// The low pass kernel is a Gaussian around the pixel's sample, so its weights give the jitter back, with the other y. None without jitter: the
// other anti-aliasing modes with this shader have none. `engine_phase`, if it's known, can be past the vanilla 8.
inline std::optional<uint32_t> FindJitterPhase(const TaaHighFrequency& constants, std::optional<uint32_t> engine_phase = std::nullopt)
{
   const auto& [top, middle] = constants.filter_weights_3_4;
   const auto get_center = [center = middle.x](float before, float after) { return std::log(after / before) / (2.f * std::log(center * center / (before * after))); };
   const float2 center = {get_center(top.w, middle.y), get_center(top.y, middle.w)};
   constexpr float TOLERANCE = 0.02f; // The phases are at least 0.25 apart
   const auto is_phase = [&](uint32_t phase) {
      const float2 jitter = GetJitter(phase);
      // False for NaN
      return std::abs(center.x - jitter.x) < TOLERANCE && std::abs(center.y + jitter.y) < TOLERANCE;
   };
   if (engine_phase && is_phase(*engine_phase))
      return engine_phase;
   for (uint32_t phase = 0; phase < JITTER_PHASES; phase++)
   {
      if (is_phase(phase))
         return phase;
   }
   return std::nullopt;
}

struct Projection
{
   float vertical_fov = 0.f; // Radians
   float near_plane = 0.f; // In the game's units
   float far_plane = 0.f;
};

// Of this frame, a scope's zoom included
inline std::optional<Projection> FindProjection(const TaaLowFrequency& constants)
{
   const auto get_length = [](float x, float y, float z) { return std::sqrt(x * x + y * y + z * z); };
   const float4 &top_left = constants.frustum_top_left, &top_right = constants.frustum_top_right;
   const float4 &bottom_left = constants.frustum_bottom_left, &bottom_right = constants.frustum_bottom_right;
   const float height = get_length(top_left.x - bottom_left.x, top_left.y - bottom_left.y, top_left.z - bottom_left.z);
   const float depth = get_length(top_left.x + top_right.x + bottom_left.x + bottom_right.x, top_left.y + top_right.y + bottom_left.y + bottom_right.y,
                          top_left.z + top_right.z + bottom_left.z + bottom_right.z) /
      4.f;
   const float4& row = constants.projection_matrix_z;
   const Projection projection = {.vertical_fov = 2.f * std::atan(height / 2.f / depth), .near_plane = row.w / row.z, .far_plane = row.w / (1.f + row.z)};
   if (!(projection.vertical_fov > 0.f && projection.near_plane > 0.f && projection.far_plane > projection.near_plane && std::isfinite(projection.far_plane)))
      return std::nullopt;
   return projection;
}
} // namespace Doom
