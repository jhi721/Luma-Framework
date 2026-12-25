#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Luma::Effects::FG {
// When Luma's own presenter shows the generated frames and the rendered one after them. All times are in ms, of LowLatency::GetTimeMs. For each rendered
// frame: StartFrame, GetFirstMs once the first image is in the swapchain, and GetNextMs after each generated one.
class FramePacing
{
public:
   // `done_ms`: when its generated frames were done, or the frame itself without any. Returns how many of them to show: none without a pace to follow yet.
   uint32_t StartFrame(double done, uint32_t generated_frames)
   {
      const double frame_ms = done - done_ms;
      done_ms = done;
      if (frame_ms > MAX_FRAME_MS)
      {
         average_ms = 0.0;
         last_shown_ms = 0.0;
      }
      else
         average_ms = average_ms > 0.0 ? std::lerp(average_ms, frame_ms, SMOOTHING) : frame_ms;
      generated = average_ms > 0.0 ? generated_frames : 0;
      return generated;
   }

   // `last_copy_ms`: how long that image's copy to the swapchain took. Returns 0, at once, without generated frames.
   double GetFirstMs(double last_copy_ms)
   {
      copy_ms = copy_ms > 0.0 ? std::lerp(copy_ms, last_copy_ms, SMOOTHING) : last_copy_ms;
      if (generated == 0)
         return last_shown_ms = 0.0;
      const double step_ms = GetStepMs();
      const double earliest_ms = done_ms + copy_ms + average_ms * (MARGIN + (generated > 1 ? MULTI_FRAME_PHASE : 0.0));
      // A little faster than the pace, or a delay would stay for good
      const double cadence_ms = last_shown_ms > 0.0 ? last_shown_ms + step_ms - average_ms * 0.02 : earliest_ms;
      return last_shown_ms = std::max(std::clamp(cadence_ms, earliest_ms, earliest_ms + step_ms * 0.75), last_shown_ms + step_ms * CATCH_UP);
   }

   // `is_behind`: the next rendered frame is done already
   double GetNextMs(bool is_behind) { return last_shown_ms += GetStepMs() * (is_behind ? CATCH_UP : 1.0); }

private:
   static constexpr double MAX_FRAME_MS = 100.0; // Longer ones are loading or a pause, not a pace to follow
   static constexpr double SMOOTHING = 0.1;
   static constexpr double CATCH_UP = 0.8; // Of the pace, for late frames. Shown at once instead, they'd come in pairs.
   static constexpr double MARGIN = 0.05; // Of a rendered frame, for the jitter of both clocks
   // Of a rendered frame. DLSS holds the GPU for about 2 ms without a break, right when one of many frames is due: this moves them off it.
   static constexpr double MULTI_FRAME_PHASE = 0.15;

   double GetStepMs() const { return average_ms / (1 + generated); }

   double average_ms = 0.0, copy_ms = 0.0; // Of a rendered frame, and of the copy to the swapchain
   double done_ms = 0.0, last_shown_ms = 0.0; // Of the last ones
   uint32_t generated = 0;
};
} // namespace Luma::Effects::FG
