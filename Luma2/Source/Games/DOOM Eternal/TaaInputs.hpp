#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "Common/Math.hpp"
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
   std::array<float4, 7> rest; // The weapon's depth range and bias first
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
   std::array<float, 3> padding;
};

static_assert(sizeof(TaaView) == 14 * 16 && sizeof(TaaInstance) == 4 * 16 && sizeof(TaaInputs) == 20 * 16);

// Why the game's TAA drew a frame that an upscaler should have
enum class SrFallback : uint8_t
{
   None,
   Scaled, // By the game's dynamic resolution
   NoJitter, // Not known: without it, or with another kernel
   Inputs,
   Exposure, // Not known yet
   Failed,
   Count,
};

inline constexpr auto SR_FALLBACK_NAMES = std::to_array<std::string_view>({"none", "the scene's size isn't the output's", "no known jitter", "inputs", "exposure", "a pass or the upscaler failed"});
static_assert(SR_FALLBACK_NAMES.size() == size_t(SrFallback::Count));

// What is known of a frame before anything is drawn
struct FrameState
{
   bool has_constants = false;
   bool is_full_size = false;
   bool has_jitter = false;
   bool has_inputs = false;
};

// The one that the player can do something about first
constexpr SrFallback FindFallback(const FrameState& state)
{
   if (!state.has_constants)
      return SrFallback::Inputs;
   if (!state.is_full_size)
      return SrFallback::Scaled;
   if (!state.has_jitter)
      return SrFallback::NoJitter;
   return state.has_inputs ? SrFallback::None : SrFallback::Inputs;
}

// Keeps the upscaler away from a scene whose size changes: each new one would make its textures and its feature again. One thread at a time.
class FullSizeGate
{
public:
   static constexpr uint32_t HELD_FRAMES = 8; // Luma holds the engine at 100%, which takes effect a few frames after an upscaler is chosen
   static constexpr uint32_t FREE_FRAMES = 600; // It couldn't, so the size may change again at any time

   // Once per frame with an upscaler. True: it may draw.
   bool Pass(uint2 scene, uint2 output, bool is_held)
   {
      if (scene.x != output.x || scene.y != output.y)
      {
         // Longer each time that it was open for a short while only: the engine isn't held then, whatever the reason
         if (full_frames >= wait)
            wait = !is_held ? FREE_FRAMES : (full_frames < FREE_FRAMES ? std::min(wait * 2, FREE_FRAMES) : HELD_FRAMES);
         full_frames = 0;
         return false;
      }
      full_frames = std::min(full_frames + 1, FREE_FRAMES);
      return full_frames >= wait;
   }

private:
   uint32_t wait = 0; // Frames of the output's size before it opens
   uint32_t full_frames = FREE_FRAMES; // In a row, up to that many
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

   // After each frame of the TAA. One that the game's TAA drew isn't in the upscaler's history.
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
