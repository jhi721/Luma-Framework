#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>

// The game's Adaptive Resolution Scaling for an upscaler: the same scale on both axes, for the frame rate that the player wants. The engine's own only
// knows 60 fps, scales the width first, and counts neither the last passes of a frame nor Luma's.
namespace Wolfenstein2 {
struct AdaptiveLimits
{
   float target_ms = 1000.f / 60.f; // Of a frame
   float min_ratio = 0.5f; // Of the output's width and height
   bool generates = false; // Frame generation takes a part of the GPU's time that the engine doesn't count
};

// The rendered frames per second to aim at. Frame generation's limiter holds those on screen, `multiplier` for each rendered one, at `limit_fps` (0 for
// none): with a higher target its waiting would look like a slow GPU.
constexpr float GetRenderedTarget(float target_fps, float limit_fps, uint32_t multiplier)
{
   return limit_fps > 0.f && multiplier > 0 ? std::min(target_fps, limit_fps / float(multiplier)) : target_fps;
}

// Once per frame, on one thread. A lower scale comes after a window that is too slow, or at once after a few frames in a row that are far too slow, a
// higher one after several windows that leave room for it.
class AdaptiveScale
{
public:
   static constexpr float STEP = 1.f / 40.f; // Whole pixels of the displays' sizes, and few enough changes

   // `gpu_ms`: the engine's last GPU time, 0 without one. `frame_ms`: since the last call. Returns the ratio for the next frame.
   float Update(float gpu_ms, float frame_ms, const AdaptiveLimits& limits)
   {
      ratio = std::clamp(ratio, limits.min_ratio, 1.f);
      constexpr float SAME_TARGET = 0.02f; // Of it
      if (std::abs(limits.target_ms - last_target_ms) > last_target_ms * SAME_TARGET)
      {
         // A frame rate limit that comes with it may have passed for what the engine doesn't count, which only ever falls by itself
         last_target_ms = limits.target_ms;
         rest_ms = -1.f;
         trials = pause = 0;
         next_pause = FIRST_PAUSE;
         Restart();
      }
      constexpr float MAX_FRAME_MS = 250.f; // A longer one is a loading or a stall
      if (!(frame_ms < MAX_FRAME_MS))
      {
         Restart();
         return ratio;
      }
      if (skipped < SETTLE_FRAMES)
      {
         skipped++;
         return ratio;
      }
      if (!(gpu_ms > 0.f))
         return ratio;
      if (IsSuddenlySlow(gpu_ms, limits))
      {
         Lower(slow_ms, limits);
         return ratio;
      }
      gpu_times[count] = gpu_ms;
      frame_times[count] = frame_ms;
      if (++count == WINDOW)
      {
         count = 0;
         OnWindow(GetMedian(gpu_times), GetMedian(frame_times), limits);
      }
      return ratio;
   }

private:
   static constexpr size_t WINDOW = 8;
   static constexpr uint32_t SETTLE_FRAMES = 5; // From a new scale to its first GPU time
   static constexpr uint32_t CALM_WINDOWS = 4, MAX_CALM_WINDOWS = 32; // Before a higher scale: twice as many after one that didn't last
   static constexpr uint32_t SLOW_FRAMES = 3; // In a row, for a lower scale at once: one or two are a hitch
   static constexpr uint32_t FIRST_PAUSE = 64, MAX_PAUSE = 512; // Windows after a lower scale that didn't help
   static constexpr float SLOW = 0.95f; // Of the target: what is left has to stay free

   using Window = std::array<float, WINDOW>;

   static float GetMedian(Window values)
   {
      std::ranges::nth_element(values, values.begin() + WINDOW / 2);
      return values[WINDOW / 2];
   }

   // `slow_ms` is then the shortest GPU time of these frames
   bool IsSuddenlySlow(float gpu_ms, const AdaptiveLimits& limits)
   {
      constexpr float FAR_TOO_SLOW = 1.1f; // Of the target
      if (rest_ms < 0.f || gpu_ms + rest_ms <= limits.target_ms * FAR_TOO_SLOW)
      {
         slow_frames = 0;
         return false;
      }
      slow_ms = slow_frames == 0 ? gpu_ms : std::min(slow_ms, gpu_ms);
      return ++slow_frames >= SLOW_FRAMES;
   }

   // As if all of the engine's part followed the pixels. Some of it doesn't: a higher scale takes less than this, and a lower one saves less.
   float GetRatio(float gpu_ms, const AdaptiveLimits& limits) const
   {
      constexpr float AIM = 0.9f; // Of the target: Windows and other programs need the GPU too
      const float change = (limits.target_ms * AIM - rest_ms) / gpu_ms;
      return ratio * std::sqrt(std::clamp(change, 0.5f, 1.25f));
   }

   void Lower(float gpu_ms, const AdaptiveLimits& limits)
   {
      calm_windows = 0;
      slowest_calm_ms = 0.f;
      slow_frames = 0;
      Change(std::min(GetRatio(gpu_ms, limits), ratio - STEP), limits);
   }

   // Frames that are late, or have nothing left, though they should be fast enough: there is more that the engine doesn't count, or something else is
   // slow (the CPU, a frame rate limit). With vertical sync their time doesn't tell which, as they wait for the next refresh. So a lower scale is
   // tried, and taken back if it doesn't help.
   bool TryLower(float gpu_ms, float frame_ms, const AdaptiveLimits& limits)
   {
      constexpr float MISSED = 1.02f; // Of the target: a frame rate limit at it isn't slow
      constexpr float LIMITED = 0.995f; // Of the target: from here on it can be a frame rate limit at it
      constexpr float LATE_FRAMES = 3.f; // Of the last windows: one or two are a hitch
      constexpr float KEPT = 0.9f; // Of them at each window: a few late frames each second are seen too
      // The least of the target that the engine's part takes when the GPU can be why, before the first trial
      const float gpu_bound = limits.generates ? 0.35f : 0.6f;
      constexpr uint32_t MAX_TRIALS = 5; // In a row, each a few percent lower
      if (pause > 0)
         pause--;
      late_frames = late_frames * KEPT + float(std::ranges::count_if(frame_times, [&](float time) { return time > limits.target_ms * MISSED; }));
      const bool late = late_frames >= LATE_FRAMES || (frame_ms > limits.target_ms * SLOW && frame_ms < limits.target_ms * LIMITED);
      if (late && pause == 0 && trials < MAX_TRIALS && (trials > 0 || gpu_ms >= limits.target_ms * gpu_bound) && ratio > limits.min_ratio)
      {
         if (trials++ == 0)
         {
            ratio_before = ratio;
            rest_before_ms = rest_ms;
            gpu_before_ms = gpu_ms;
            frame_before_ms = frame_ms;
         }
         rest_ms = std::min(frame_ms, limits.target_ms) - gpu_ms;
         Lower(gpu_ms, limits);
         return true;
      }
      if (std::exchange(trials, 0) == 0)
         return false;
      if (!late)
      {
         next_pause = FIRST_PAUSE;
         return false;
      }
      // Still late, but shorter by what the engine's part lost: the GPU is why, and what the engine doesn't count is all of the rest
      constexpr float HELPED = 0.5f; // Of that loss
      constexpr float NOISE = 0.03f; // Of the engine's part: a smaller loss tells nothing
      if (gpu_before_ms - gpu_ms > gpu_before_ms * NOISE && frame_before_ms - frame_ms > (gpu_before_ms - gpu_ms) * HELPED)
      {
         rest_ms = frame_ms - gpu_ms;
         return false;
      }
      ratio = ratio_before;
      rest_ms = rest_before_ms;
      pause = next_pause;
      next_pause = std::min(next_pause * 2, MAX_PAUSE);
      Restart();
      return true;
   }

   void OnWindow(float gpu_ms, float frame_ms, const AdaptiveLimits& limits)
   {
      constexpr float FIRST_REST = 0.12f; // Of the engine's part. Rather too little: late frames tell, and with vertical sync nothing else does.
      constexpr float SHORTER = 0.1f; // How much a single window tells: each has the noise of two times of different frames
      // What the engine doesn't count: at most what is left of the frame
      const float left = std::max(frame_ms - gpu_ms, 0.f);
      if (rest_ms < 0.f)
         rest_ms = gpu_ms * FIRST_REST;
      if (left < rest_ms)
         rest_ms += (left - rest_ms) * SHORTER;

      if (trials == 0 && gpu_ms + rest_ms > limits.target_ms * SLOW) // Else the trial tells first
      {
         Lower(gpu_ms, limits);
         return;
      }
      if (TryLower(gpu_ms, frame_ms, limits))
         return;
      slowest_calm_ms = std::max(slowest_calm_ms, gpu_ms);
      if (++calm_windows < needed_windows)
         return;
      const float higher = GetRatio(slowest_calm_ms, limits);
      calm_windows = 0;
      slowest_calm_ms = 0.f;
      if (higher >= std::min(ratio + STEP, 1.f))
         Change(higher, limits);
   }

   void Change(float wanted, const AdaptiveLimits& limits)
   {
      constexpr float ROUNDING = 1e-3f; // Of a step
      const float changed = std::clamp(std::floor(wanted / STEP + ROUNDING) * STEP, limits.min_ratio, 1.f);
      if (changed == ratio)
         return;
      const bool raises = changed > ratio;
      if (raises && raised)
         needed_windows = CALM_WINDOWS;
      else if (!raises && raised)
         needed_windows = std::min(needed_windows * 2, MAX_CALM_WINDOWS);
      raised = raises;
      ratio = changed;
      Restart();
   }

   void Restart()
   {
      count = 0;
      skipped = 0;
      slow_frames = 0;
      late_frames = 0.f;
      calm_windows = 0;
      slowest_calm_ms = 0.f;
   }

   float ratio = 1.f;
   float last_target_ms = 0.f;
   float rest_ms = -1.f; // Of a frame, beyond the engine's GPU time. Below 0: not known yet.
   Window gpu_times = {};
   Window frame_times = {};
   size_t count = 0;
   uint32_t skipped = 0;
   uint32_t slow_frames = 0; // In a row
   float slow_ms = 0.f;
   float late_frames = 0.f; // Fewer the longer ago
   uint32_t calm_windows = 0;
   uint32_t needed_windows = CALM_WINDOWS;
   uint32_t trials = 0; // Of a lower scale, in a row
   uint32_t pause = 0, next_pause = FIRST_PAUSE;
   float ratio_before = 1.f, rest_before_ms = 0.f, gpu_before_ms = 0.f, frame_before_ms = 0.f; // The trials
   bool raised = false; // By the last change
   float slowest_calm_ms = 0.f;
};

#if DEVELOPMENT
// Scales that don't depend on the load, to test what a change does to the image and the frame times
enum class ScalePattern : int32_t
{
   Off,
   Smallest,
   Largest,
   StepEachFrame, // Down and up again
   Jumps, // From the smallest to the largest and back every 8 frames
   Turns, // The same every frame
   Scattered, // Another one each frame
   Count,
};

inline float GetPatternRatio(ScalePattern pattern, uint32_t frame, float min_ratio)
{
   constexpr float STEPS = 1.f / AdaptiveScale::STEP;
   const auto count = uint32_t((1.f - min_ratio) * STEPS + 0.5f);
   const auto get_step = [&]() -> uint32_t { // Below 100%
      switch (pattern)
      {
      case ScalePattern::Smallest: return count;
      case ScalePattern::StepEachFrame: return count == 0 ? 0 : (frame / count % 2 == 0 ? frame % count : count - frame % count);
      case ScalePattern::Jumps: return frame / 8 % 2 * count;
      case ScalePattern::Turns: return frame % 2 * count;
      case ScalePattern::Scattered: return (frame * 2654435761u >> 16) % (count + 1);
      default: return 0;
      }
   };
   return std::max(1.f - float(get_step()) / STEPS, min_ratio);
}
#endif

// The mips' bias follows the scale in coarse steps, as the engine makes its samplers anew for each
class HeldRatio
{
public:
   // A ratio within a quarter of a mip of `ratio`
   float Update(float ratio)
   {
      constexpr float MAX_DIFFERENCE = 0.25f; // Of log2
      if (!(std::abs(std::log2(ratio / held)) < MAX_DIFFERENCE))
         held = ratio;
      return held;
   }

private:
   float held = 1.f;
};
} // namespace Wolfenstein2
