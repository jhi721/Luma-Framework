#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "Common/Math.hpp"
#include "DeviceData/ViewProjectionCamera.hpp"
#include "Effects/MotionVectors/MotionVectorObjects.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

// What the game's TAA tells about its frame, from its two constant buffers alone
namespace Wolfenstein2 {
using Luma::Math::float2;
using Luma::Math::float4;

struct TaaView
{
   float4 projection_matrix_z;
   float4 frustum_top_left; // The view's corners at a depth of 1, without the jitter. w is another value.
   float4 frustum_top_right;
   float4 resolution_scale; // Scale, 1 / scale
   float4 frustum_bottom_left;
   float4 frustum_bottom_right;
   float4 view_origin;
   std::array<float4, 3> previous_view_projection; // Rows W, X and Y, to UV
   float4 renderer_parms; // x: 1 with the game's Deferred Rendering
   std::array<float4, 2> filter_weights_0_1; // The sharpening kernel, its last one is in filter_weights_2
   std::array<float4, 2> filter_weights_3_4; // The low pass one, by rows from the top left, its last one is in filter_weights_5
   float4 filter_weights_2;
   float4 filter_weights_5;
   float4 motion_blur_parms;
};

struct TaaInstance
{
   float4 tex_size; // Of the targets: size, 1 / size
   float4 fragment_position_to_view_texture;
   float4 previous_tex_size;
   float4 downsample_type;
};

// "Luma_Wolfenstein2_SRInputs.hlsl"'s constant buffer
struct TaaInputs
{
   TaaView view;
   TaaInstance instance;
   float4 previous_origin; // GetPreviousOrigin
   float reactive_scale = 1.f;
   float reactive_threshold = 0.f;
   float reactive_change = 0.f;
   float has_reactivity = 0.f; // 1 with the previous frame's
   float2 previous_scene_size; // Of the previous frame's reactivity
   float2 padding;
};

static_assert(sizeof(TaaView) == 18 * 16 && sizeof(TaaInstance) == 4 * 16 && sizeof(TaaInputs) == 25 * 16);

// Why the game's TAA drew a frame that an upscaler should have
enum class SrFallback : uint8_t
{
   None,
   NoJitter, // One of the game's modes without it
   ResolutionScale, // Not Luma's
   Asynchronous, // A scaled frame whose post process isn't on the TAA's queue
   DeferredRendering,
   Inputs,
   Exposure, // Not known yet
   Failed,
   Count,
};

inline constexpr auto SR_FALLBACK_NAMES = std::to_array<std::string_view>({"none", "no jitter", "the game's resolution scale", "the game's asynchronous post process", "the game's deferred rendering", "inputs", "exposure", "a pass or the upscaler failed"});
static_assert(SR_FALLBACK_NAMES.size() == size_t(SrFallback::Count));

// The view's origin through the previous view projection's rows. In doubles: its terms are far larger than what is left of them.
constexpr float4 GetPreviousOrigin(const TaaView& view)
{
   const auto project = [&origin = view.view_origin](const float4& row) { return float(double(origin.x) * row.x + double(origin.y) * row.y + double(origin.z) * row.z + row.w); };
   return {project(view.previous_view_projection[0]), project(view.previous_view_projection[1]), project(view.previous_view_projection[2])};
}

inline constexpr uint32_t JITTER_PHASES = 8;

// How far the image is moved, in rendered pixels, y down
constexpr float2 GetJitter(uint32_t phase)
{
   return {-Luma::Effects::SR::HaltonSequence(phase, 3), Luma::Effects::SR::HaltonSequence(phase, 2)};
}

// The low pass kernel is a Gaussian around the pixel's sample, so its weights give the jitter back, with the other y. None without jitter, and with
// another kernel ("r_TAALowPassResolveFilter"). Only the engine's own phase tells more than 8 of them apart: it's checked against the kernel.
inline std::optional<uint32_t> FindJitterPhase(const TaaView& view, std::optional<uint32_t> engine_phase = std::nullopt)
{
   const auto& [top, middle] = view.filter_weights_3_4;
   const auto get_center = [center = middle.x](float before, float after) { return std::log(after / before) / (2.f * std::log(center * center / (before * after))); };
   const float2 center = {get_center(top.w, middle.y), get_center(top.y, middle.w)};
   const auto matches = [&center](uint32_t phase) {
      constexpr float TOLERANCE = 0.02f; // The first 8 are at least 0.1 apart
      const float2 jitter = GetJitter(phase);
      return std::abs(center.x - jitter.x) < TOLERANCE && std::abs(center.y + jitter.y) < TOLERANCE; // False for NaN
   };
   if (engine_phase && matches(*engine_phase))
      return engine_phase;
   for (uint32_t phase = 0; phase < JITTER_PHASES; phase++)
   {
      if (matches(phase))
         return phase;
   }
   return std::nullopt;
}

struct Projection
{
   float vertical_fov = 0.f; // Radians
   float near_plane = 0.f; // Meters
   float far_plane = 0.f;
};

// Of this frame, a scope's zoom included
inline std::optional<Projection> FindProjection(const TaaView& view)
{
   const auto get_length = [](float x, float y, float z) { return std::sqrt(x * x + y * y + z * z); };
   const float4 &top_left = view.frustum_top_left, &top_right = view.frustum_top_right;
   const float4 &bottom_left = view.frustum_bottom_left, &bottom_right = view.frustum_bottom_right;
   const float height = get_length(top_left.x - bottom_left.x, top_left.y - bottom_left.y, top_left.z - bottom_left.z);
   const float depth = get_length(top_left.x + top_right.x + bottom_left.x + bottom_right.x, top_left.y + top_right.y + bottom_left.y + bottom_right.y,
                          top_left.z + top_right.z + bottom_left.z + bottom_right.z) /
      4.f;
   const float4& row = view.projection_matrix_z;
   const Projection projection = {.vertical_fov = 2.f * std::atan(height / 2.f / depth), .near_plane = row.w / row.z, .far_plane = row.w / (1.f + row.z)};
   if (!(projection.vertical_fov > 0.f && projection.near_plane > 0.f && projection.far_plane > projection.near_plane && std::isfinite(projection.far_plane)))
      return std::nullopt;
   return projection;
}

// This frame's view, projection and reprojection to the last one, for frame generation, all without the jitter and the same at any resolution scale.
// None from constants that make no sense.
inline std::optional<Luma::Camera> FindCamera(const TaaInputs& inputs)
{
   using Luma::Effects::MotionVectors::Matrix44D;
   using Vector = std::array<double, 3>;
   const TaaView& view = inputs.view;
   const auto combine = [&view](double top_left, double top_right, double bottom_left, double bottom_right) {
      const auto get = [&](float float4::* axis) {
         return (top_left * (view.frustum_top_left.*axis) + top_right * (view.frustum_top_right.*axis) + bottom_left * (view.frustum_bottom_left.*axis) + bottom_right * (view.frustum_bottom_right.*axis)) / 4.0;
      };
      return Vector{get(&float4::x), get(&float4::y), get(&float4::z)};
   };
   const auto dot = [](const Vector& a, const Vector& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
   // From the view's origin at a depth of 1: to the right edge, the top one and the center, a step of clip space's x, y and w
   const std::array<Vector, 3> axes = {combine(-1.0, 1.0, -1.0, 1.0), combine(1.0, 1.0, -1.0, -1.0), combine(1.0, 1.0, 1.0, 1.0)};
   const Vector origin = {view.view_origin.x, view.view_origin.y, view.view_origin.z};
   const double depth_z = view.projection_matrix_z.z, depth_w = view.projection_matrix_z.w; // Device depth = depth_w / view depth - depth_z

   // For row vectors, as Camera's
   Matrix44D view_projection;
   for (size_t axis = 0; axis < axes.size(); axis++)
   {
      const size_t column = (axis == 2 ? 3 : axis);
      const double length_squared = dot(axes[axis], axes[axis]);
      for (size_t row = 0; row < 3; row++)
      {
         view_projection.m[row * 4 + column] = axes[axis][row] / length_squared;
      }
      view_projection.m[12 + column] = -dot(axes[axis], origin) / length_squared;
   }
   for (size_t row = 0; row < 4; row++)
   {
      view_projection.m[row * 4 + 2] = (row == 3 ? depth_w : 0.0) - depth_z * view_projection.m[row * 4 + 3];
   }
   std::optional<Luma::Camera> camera = Luma::MakeViewProjectionCamera(view_projection.m.data(), /*row_vectors*/ true, /*meters_per_unit*/ 1.0);
   if (!camera)
      return std::nullopt;

   // Clip space to the offset from the view's origin and its 1, z = depth_w * 1 - depth_z * w, and that through the previous rows
   const std::array<float4, 3>& previous = view.previous_view_projection;
   const Vector previous_origin = {inputs.previous_origin.x, inputs.previous_origin.y, inputs.previous_origin.z};
   const auto get_length = [](const float4& row) { return std::hypot(double(row.x), double(row.y), double(row.z)); };
   // An empty row leaves a matrix whose inverse is finite only by its rounding
   if (!std::ranges::all_of(previous, [&](const float4& row) { return get_length(row) > 0.0; }))
      return std::nullopt;
   const double scale = 1.0 / get_length(previous[0]); // To the view's depth
   Matrix44D clip_to_prev_clip;
   for (size_t row = 0; row < 4; row++)
   {
      const size_t axis = (row == 3 ? 2 : row);
      const double one = (row == 2 ? 1.0 / depth_w : (row == 3 ? depth_z / depth_w : 0.0));
      const auto project = [&](size_t i) {
         const double offset = (row == 2 ? 0.0 : dot(axes[axis], {previous[i].x, previous[i].y, previous[i].z}));
         return (offset + previous_origin[i] * one) * scale;
      };
      const double w = project(0), u = project(1), v = project(2);
      double* const to = &clip_to_prev_clip.m[row * 4];
      to[0] = 2.0 * u - w;
      to[1] = w - 2.0 * v;
      to[2] = depth_w * one - depth_z * w;
      to[3] = w;
   }
   const auto to_float = [](double value) { return float(value); };
   std::ranges::transform(clip_to_prev_clip.m, camera->clip_to_prev_clip, to_float);
   std::ranges::transform(clip_to_prev_clip.GetInverted().m, camera->prev_clip_to_clip, to_float);
   const auto is_finite = [](float value) { return std::isfinite(value); };
   if (!std::ranges::all_of(camera->clip_to_prev_clip, is_finite) || !std::ranges::all_of(camera->prev_clip_to_clip, is_finite))
      return std::nullopt;
   return camera;
}
} // namespace Wolfenstein2
