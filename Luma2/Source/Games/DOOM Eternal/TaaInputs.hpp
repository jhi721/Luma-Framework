#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

#include "Common/Math.hpp"
#include "DeviceData/ViewProjectionCamera.hpp"
#include "Effects/MotionVectors/MotionVectorObjects.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

// What the game's TAA tells about its frame, from its two constant buffers alone
namespace DoomEternal {
using Luma::Math::float2;
using Luma::Math::float4;
using Luma::Math::uint2;

struct TaaView
{
   float4 projection_matrix_z; // Of a depth with near 0 and far 1
   float4 projection_matrix_y;
   float4 render_view_size;
   std::array<float4, 2> filter_weights_0_1; // By rows from the top left, the last one is in filter_weights_2
   float4 filter_weights_2;
   float4 motion_blur_parms;
   float weapon_depth_end; // Of a depth with near 0 and far 1: what is nearer is the weapon, whose depth is squeezed by the bias
   float weapon_depth_bias;
   std::array<float, 3> frustum_top_left; // From the view's origin at a depth of 1: to the top left corner, without the jitter
   std::array<float, 3> frustum_x; // From there to the right edge
   std::array<float, 3> frustum_y; // And to the bottom one
   std::array<float, 3> view_origin; // Meters, z up
   std::array<float, 3> origin_delta; // From the last frame's
   std::array<float, 11> rest;
};

struct TaaInstance
{
   float4 tex_size; // Of the targets: size, 1 / size
   float4 position_to_view_texture;
   float4 previous_tex_size;
   float4 luminance_threshold;
};

// "Luma_DoomEternal_SRInputs.hlsl"'s constant buffer
struct TaaInputs
{
   TaaView view;
   TaaInstance instance;
   float reactive_scale = 1.f;
   float reactive_threshold = 0.f;
   float reactive_change = 0.f;
   float has_reactivity = 0.f; // 1 with the previous frame's
   float has_blur_layers = 0.f; // 1 with the scene from before and after the depth of field
   float padding = 0.f;
   float2 render_size; // The scene's. "tex_size" is the output's.
};

static_assert(offsetof(TaaView, projection_matrix_y) == 16 && offsetof(TaaView, weapon_depth_end) == 112 && offsetof(TaaView, frustum_top_left) == 120 && offsetof(TaaView, frustum_x) == 132 && offsetof(TaaView, frustum_y) == 144 &&
   offsetof(TaaView, view_origin) == 156 && offsetof(TaaView, origin_delta) == 168 && offsetof(TaaView, rest) == 180);
static_assert(sizeof(TaaView) == 14 * 16 && sizeof(TaaInstance) == 4 * 16 && sizeof(TaaInputs) == 20 * 16);

// The same of what the game runs in place of the TAA without anti-aliasing (0x6A55AA44)
struct NoTaaView
{
   float4 projection_matrix_z;
   float4 projection_matrix_y;
   float4 render_view_size;
   float4 motion_blur_parms;
   float4 depth_range_bias;
};

// What the motion blur's input needs of it
constexpr TaaView GetTaaView(const NoTaaView& view)
{
   TaaView full = {.projection_matrix_z = view.projection_matrix_z, .projection_matrix_y = view.projection_matrix_y, .render_view_size = view.render_view_size, .motion_blur_parms = view.motion_blur_parms};
   full.weapon_depth_end = view.depth_range_bias.x;
   full.weapon_depth_bias = view.depth_range_bias.y;
   return full;
}

constexpr float4 GetTexSize(uint2 size)
{
   return {float(size.x), float(size.y), 1.f / float(size.x), 1.f / float(size.y)};
}

// Whether the game's own pass would draw the scene into a corner: it reads it at the target's pixels
constexpr bool IsSmallScene(uint2 scene, uint2 target)
{
   return scene.x < target.x || scene.y < target.y;
}

// Why no upscaler drew a frame that one should have
enum class SrFallback : uint8_t
{
   None,
   Scaled, // By the game's dynamic resolution, or not yet as Luma asked for
   NoJitter, // Not known: without it, or with another kernel
   Inputs,
   Exposure, // Not known yet
   Failed,
   Count,
};

inline constexpr auto SR_FALLBACK_NAMES = std::to_array<std::string_view>({"none", "the scene doesn't have the expected size", "no known jitter", "inputs", "exposure", "a pass or the upscaler failed"});
static_assert(SR_FALLBACK_NAMES.size() == size_t(SrFallback::Count));

// What is known of a frame before anything is drawn
struct FrameState
{
   bool has_constants = false;
   bool has_expected_size = false;
   bool has_jitter = false;
   bool has_inputs = false;
};

// The one that the player can do something about first
constexpr SrFallback FindFallback(const FrameState& state)
{
   if (!state.has_constants)
      return SrFallback::Inputs;
   if (!state.has_expected_size)
      return SrFallback::Scaled;
   if (!state.has_jitter)
      return SrFallback::NoJitter;
   return state.has_inputs ? SrFallback::None : SrFallback::Inputs;
}

// Keeps the upscaler away from a scene whose size changes by itself: each new one would make its textures and its feature again. One thread at a time.
class FullSizeGate
{
public:
   static constexpr uint32_t HELD_FRAMES = 8; // Luma holds the engine at one size, which takes effect a few frames after an upscaler is chosen
   static constexpr uint32_t FREE_FRAMES = 600; // It couldn't, so the size may change again at any time
   static constexpr uint32_t SETTLING_FRAMES = 60; // The most that the engine may take to follow a size that Luma asked for

   // Luma asks the engine for another size: the upscaler is back with the first frame that has it
   void Expect()
   {
      wait = 0;
      full_frames = FREE_FRAMES;
      settling = SETTLING_FRAMES;
   }

   // Once per frame with an upscaler. `expected`: the output's size, or the smaller one that Luma asked for. True: it may draw.
   bool Pass(uint2 scene, uint2 expected, bool is_held)
   {
      const bool is_other = scene.x != expected.x || scene.y != expected.y;
      is_following = is_other && settling > 0;
      settling -= settling > 0;
      if (is_other)
      {
         if (is_following)
            return false;
         // Longer each time that it was open for a short while only: the engine isn't held then, whatever the reason
         if (full_frames >= wait)
            wait = !is_held ? FREE_FRAMES : (full_frames < FREE_FRAMES ? std::min(wait * 2, FREE_FRAMES) : HELD_FRAMES);
         full_frames = 0;
         return false;
      }
      full_frames = std::min(full_frames + 1, FREE_FRAMES);
      return full_frames >= wait;
   }

   // Whether the engine didn't have the size that Luma asked for yet, in the last frame of "Pass"
   bool IsFollowing() const
   {
      return is_following;
   }

private:
   uint32_t wait = 0; // Frames of the expected size before it opens
   uint32_t full_frames = FREE_FRAMES; // In a row, up to that many
   uint32_t settling = 0; // Frames left in which another size is what the engine still had
   bool is_following = false;
};

// Holds the render scale at 100% while the upscaler keeps failing below it, where Luma's plain upscale is all that is left. One thread at a time.
class RenderScaleHold
{
public:
   static constexpr uint32_t FAILED_FRAMES = 120; // In a row, until it holds
   static constexpr uint32_t MIN_DRAWN_FRAMES = 60; // In a row at 100%, until it lets go
   static constexpr uint32_t MAX_DRAWN_FRAMES = MIN_DRAWN_FRAMES << 8; // Twice as many each time, as the engine makes its images again for each change
   static constexpr uint32_t STABLE_FRAMES = 600; // In a row below 100%, until the next hold is a short one again

   struct Choice
   {
      float scale = 1.f; // The user's
      int32_t upscaler = -1;
      uint2 output;
   };

   // At each present. Another choice starts over.
   void Update(const Choice& current)
   {
      if (current.scale == choice.scale && current.upscaler == choice.upscaler && current.output == choice.output)
         return;
      *this = {};
      choice = current;
   }

   // Once per frame of the TAA with an upscaler. `is_following`: FullSizeGate's. `asked`: the scale that the engine was asked for.
   void End(SrFallback fallback, bool is_following, float asked)
   {
      const bool is_scaled = asked < 1.f;
      if (is_scaled == IsHeld())
         return; // The engine wasn't asked for the last decision yet, or is at 100% for another reason
      const bool drew = fallback == SrFallback::None;
      drawn_frames = drew ? drawn_frames + 1 : 0;
      if (!is_scaled)
      {
         if (drawn_frames >= needed_frames)
         {
            reason = SrFallback::None;
            drawn_frames = 0;
         }
         return;
      }
      if (drawn_frames >= STABLE_FRAMES)
         needed_frames = 0;
      const bool counts = fallback != SrFallback::Scaled || !is_following;
      failed_frames = drew ? 0 : failed_frames + counts;
      if (failed_frames >= FAILED_FRAMES)
      {
         reason = fallback;
         failed_frames = 0;
         needed_frames = std::clamp(needed_frames * 2, MIN_DRAWN_FRAMES, MAX_DRAWN_FRAMES);
      }
   }

   bool IsHeld() const
   {
      return reason != SrFallback::None;
   }

   // Why the upscaler failed last before the hold. None without one.
   SrFallback GetReason() const
   {
      return reason;
   }

private:
   Choice choice;
   SrFallback reason = SrFallback::None;
   uint32_t failed_frames = 0;
   uint32_t drawn_frames = 0;
   uint32_t needed_frames = 0; // At 100%, of the last hold. 0: the next one is the first.
};

inline constexpr uint64_t MAX_FRAME_GAP = 2; // Presents between two frames in a row, as the game may record a frame before the last one's present

// None yet, or a loading screen or a video in between: they have no TAA
constexpr bool IsHistoryLost(uint64_t last_frame, uint64_t frame)
{
   return last_frame == 0 || (frame > last_frame && frame - last_frame > MAX_FRAME_GAP);
}

// Whether the upscaler's own history follows on. Any thread.
class UpscalerHistory
{
public:
   bool IsLost(uint64_t frame) const
   {
      return IsHistoryLost(last_frame, frame);
   }

   void Drop()
   {
      last_frame = 0;
   }

   // After each frame of the TAA. One that no upscaler drew isn't in its history.
   void End(SrFallback fallback, uint64_t frame)
   {
      last_frame = fallback == SrFallback::None ? frame : 0;
   }

private:
   std::atomic<uint64_t> last_frame = 0; // That an upscaler drew. 0: none.
};

inline constexpr uint32_t JITTER_PHASES = 32; // "r_TAANumSubSamples"

// How far the image is moved, in rendered pixels, y down. The vertex shaders add ("GetSubPixelOffset", 0x1CE1E40) (Halton 3, Halton 2) - 0.5 pixels before
// they turn Y around.
constexpr float2 GetJitter(uint32_t phase)
{
   return {Luma::Effects::SR::HaltonSequence(phase, 3), -Luma::Effects::SR::HaltonSequence(phase, 2)};
}

using Kernel = std::array<float, 9>;

// The engine's kernel (0x1C99980) with its default variables, "r_TAAResolveFilter" 3 (Mitchell) and "r_TAASharpening" 1. It weights by
// |offset + (x, y)| of the jitter before the shaders turn Y around, so its x is the wrong way: the image moves by (x, -y), and the pixel's sample is at
// |(offset.x - x, offset.y + y)|. A bug of the game's TAA alone, which only tells the phase here.
inline Kernel GetResolveKernel(uint32_t phase)
{
   const float2 jitter = {Luma::Effects::SR::HaltonSequence(phase, 3), Luma::Effects::SR::HaltonSequence(phase, 2)};
   Kernel weights;
   float sum = 0.f;
   for (size_t i = 0; i < weights.size(); i++)
   {
      const float x = std::hypot(float(i % 3) - 1.f + jitter.x, float(i / 3) - 1.f + jitter.y) * 2.f / 1.5f;
      float weight = 0.f;
      if (x < 1.f)
         weight = 7.f * x * x * x - 12.f * x * x + 16.f / 3.f;
      else if (x <= 2.f)
         weight = -7.f / 3.f * x * x * x + 12.f * x * x - 20.f * x + 32.f / 3.f;
      weights[i] = weight;
      sum += weight;
   }
   for (float& weight : weights)
      weight /= sum;
   return weights;
}

// The TAA's constants have the kernel but not the jitter. None without jitter and with another kernel.
inline std::optional<uint32_t> FindJitterPhase(const TaaView& view)
{
   static const std::array<Kernel, JITTER_PHASES> kernels = [] {
      std::array<Kernel, JITTER_PHASES> all;
      for (uint32_t phase = 0; phase < JITTER_PHASES; phase++)
         all[phase] = GetResolveKernel(phase);
      return all;
   }();
   const auto& [first, second] = view.filter_weights_0_1;
   const Kernel weights = {first.x, first.y, first.z, first.w, second.x, second.y, second.z, second.w, view.filter_weights_2.x};
   constexpr float TOLERANCE = 1e-3f; // Any two of them are at least 0.034 apart
   const auto found = std::ranges::find_if(kernels, [&weights](const Kernel& kernel) {
      return std::ranges::equal(weights, kernel, [](float a, float b) { return std::abs(a - b) < TOLERANCE; }); // False for NaN
   });
   return found != kernels.end() ? std::optional(uint32_t(found - kernels.begin())) : std::nullopt;
}

struct Projection
{
   float vertical_fov = 0.f; // Radians
   float near_plane = 0.f; // Meters
   float far_plane = 0.f;
};

// Of this frame, without the weapon's own field of view
inline std::optional<Projection> FindProjection(const TaaView& view)
{
   const float4& row = view.projection_matrix_z;
   Projection projection = {.vertical_fov = 2.f * std::atan(1.f / std::abs(view.projection_matrix_y.y)), .near_plane = row.w / row.z, .far_plane = row.w / (1.f + row.z)};
   if (row.z == -1.f) // Endless
      projection.far_plane = projection.near_plane * 1e6f;
   if (!(std::isfinite(view.projection_matrix_y.y) && view.projection_matrix_y.y != 0.f && projection.near_plane > 0.f && projection.far_plane > projection.near_plane && std::isfinite(projection.far_plane)))
      return std::nullopt;
   return projection;
}

// Of one TAA, kept for the next one: its constants have how far the origin moved since the engine's last frame, but not that frame's rotation and projection
struct KeptView
{
   uint64_t frame = 0; // 0: none
   std::optional<uint32_t> phase; // FindJitterPhase's
   TaaView view;
};

// Whether `last` is the engine's frame right before `current`, which the motion vectors start from. The origin shows a skipped frame in which the camera moved
// and a teleport that the engine doesn't count as motion, the jitter's phase any skipped one: one of a camera that only turned passes without a known phase.
inline bool IsPreviousView(const KeptView& last, const KeptView& current)
{
   if (IsHistoryLost(last.frame, current.frame) || (last.phase && current.phase && *current.phase != (*last.phase + 1) % JITTER_PHASES))
      return false;
   for (size_t axis = 0; axis < 3; axis++)
   {
      const double from = last.view.view_origin[axis], to = current.view.view_origin[axis], delta = current.view.origin_delta[axis];
      // All three are rounded to floats
      const double tolerance = 2.0 * std::numeric_limits<float>::epsilon() * std::max({std::abs(from), std::abs(to), std::abs(delta)});
      if (!(std::abs(from + delta - to) <= tolerance)) // False for NaN
         return false;
   }
   return true;
}

// The view, projection and reprojection to the last frame, for frame generation, all without the jitter. None from constants that make no sense. `last`: null, or
// one that makes no sense, gives a camera that stood still. The last frame's depth is as with this frame's near and far planes, as in the game's vectors.
inline std::optional<Luma::Camera> FindCamera(const TaaView& view, const TaaView* last)
{
   using Luma::Effects::MotionVectors::Matrix44D;
   using Vector = std::array<double, 3>;
   using Axes = std::array<Vector, 3>;
   constexpr double TOLERANCE = 1e-2;
   const auto dot = [](const Vector& a, const Vector& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
   const auto get_length = [&dot](const Vector& a) { return std::sqrt(dot(a, a)); };
   // From the view's origin at a depth of 1: to the right edge, the top one and the center, a step of clip space's x, y and w
   const auto find_axes = [&](const TaaView& of) -> std::optional<Axes> {
      const auto combine = [&of](double top_left, double x, double y) {
         const auto get = [&](size_t i) { return top_left * of.frustum_top_left[i] + x * of.frustum_x[i] + y * of.frustum_y[i]; };
         return Vector{get(0), get(1), get(2)};
      };
      const Axes axes = {combine(0.0, 0.5, 0.0), combine(0.0, 0.0, -0.5), combine(1.0, 0.5, 0.5)};
      // False for NaN
      const auto are_square = [&](const Vector& a, const Vector& b) { return get_length(a) > 0.0 && std::abs(dot(a, b)) < TOLERANCE * get_length(a) * get_length(b); };
      const bool are_axes = are_square(axes[0], axes[1]) && are_square(axes[1], axes[2]) && are_square(axes[2], axes[0]) && std::abs(get_length(axes[2]) - 1.0) < TOLERANCE;
      const bool is_projections = std::abs(get_length(axes[1]) * std::abs(of.projection_matrix_y.y) - 1.0) < TOLERANCE;
      return are_axes && is_projections && std::isfinite(get_length(axes[0])) ? std::optional(axes) : std::nullopt;
   };

   const std::optional<Axes> axes = FindProjection(view) ? find_axes(view) : std::nullopt;
   if (!axes)
      return std::nullopt;
   // The stored depth, near at 1 and far at 0, is depth_a + depth_b / view depth
   const double depth_a = 1.0 + view.projection_matrix_z.z, depth_b = -double(view.projection_matrix_z.w);

   // For row vectors, as Camera's
   const auto get_view_projection = [&](const Axes& of, const Vector& origin) {
      Matrix44D matrix;
      for (size_t axis = 0; axis < of.size(); axis++)
      {
         const size_t column = (axis == 2 ? 3 : axis);
         const double length_squared = dot(of[axis], of[axis]);
         for (size_t row = 0; row < 3; row++)
            matrix.m[row * 4 + column] = of[axis][row] / length_squared;
         matrix.m[12 + column] = -dot(of[axis], origin) / length_squared;
      }
      for (size_t row = 0; row < 4; row++)
         matrix.m[row * 4 + 2] = depth_a * matrix.m[row * 4 + 3] + (row == 3 ? depth_b : 0.0);
      return matrix;
   };
   const Matrix44D view_projection = get_view_projection(*axes, {view.view_origin[0], view.view_origin[1], view.view_origin[2]});
   std::optional<Luma::Camera> camera = Luma::MakeViewProjectionCamera(view_projection.m.data(), /*row_vectors*/ true, /*meters_per_unit*/ 1.0, /*inverted_depth*/ true);
   if (!camera) // An endless origin too: its planes are NaN
      return std::nullopt;

   const std::optional<Axes> last_axes = last ? find_axes(*last) : std::nullopt;
   if (!last_axes)
      return camera;
   // Without the origin, next to which the motion would be lost
   const auto& [right, up, forward] = *axes;
   const Matrix44D clip_to_offset = {{right[0], right[1], right[2], 0.0, up[0], up[1], up[2], 0.0, 0.0, 0.0, 0.0, 1.0 / depth_b, forward[0], forward[1], forward[2], -depth_a / depth_b}};
   const Matrix44D offset_to_last = {{1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, view.origin_delta[0], view.origin_delta[1], view.origin_delta[2], 1.0}};
   const Matrix44D clip_to_prev_clip = clip_to_offset * offset_to_last * get_view_projection(*last_axes, {});
   const auto is_finite = [](const auto& matrix) { return std::ranges::all_of(matrix, [](float value) { return std::isfinite(value); }); };
   Luma::Camera moved = *camera;
   const auto to_float = [](double value) { return float(value); };
   std::ranges::transform(clip_to_prev_clip.m, moved.clip_to_prev_clip, to_float);
   std::ranges::transform(clip_to_prev_clip.GetInverted().m, moved.prev_clip_to_clip, to_float);
   return is_finite(moved.clip_to_prev_clip) && is_finite(moved.prev_clip_to_clip) ? moved : camera;
}

// The automatic exposure of the post process, which the game writes on its asynchronous queue, in one of two images by turns. The TAA, on the graphics queue,
// reads the previous frame's, as the game's own DLSS does: the next one's isn't there yet. The passes may be recorded on different threads and out of order.
template <typename Exposure>
class ExposureHistory
{
public:
   void Add(uint64_t frame, const Exposure& exposure)
   {
      if (entries[0].frame != frame)
         entries[1] = entries[0];
      entries[0] = {frame, exposure};
   }

   // The newest one that isn't of the frame itself, unless there is no other
   std::optional<Exposure> Find(uint64_t frame) const
   {
      const Entry& entry = entries[0].frame == frame && !IsHistoryLost(entries[1].frame, frame) ? entries[1] : entries[0];
      return IsHistoryLost(entry.frame, frame) ? std::nullopt : std::optional(entry.exposure);
   }

   // Those that `is_gone`
   template <typename Predicate>
   void Remove(Predicate&& is_gone)
   {
      for (Entry& entry : entries)
      {
         if (entry.frame != 0 && is_gone(entry.exposure))
            entry = {};
      }
      if (entries[0].frame == 0)
         std::swap(entries[0], entries[1]);
   }

private:
   struct Entry
   {
      uint64_t frame = 0; // 0: none
      Exposure exposure = {};
   };

   std::array<Entry, 2> entries;
};
} // namespace DoomEternal
