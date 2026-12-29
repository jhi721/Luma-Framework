#pragma once

#include <cstdint>
#include <vector>

namespace Luma {
namespace Effects {
namespace LowLatency {
// All times are in ms, of this clock (QueryPerformanceCounter)
double GetTimeMs();
// The timer alone wakes up to about 0.5 ms late, so the rest is spun. At most 100 ms.
void SleepUntil(double time_ms);

// 0 of nothing. For the driver's frame reports: some join a start with another frame's end.
double GetMedian(std::vector<double>& values);

// Lowers the latency without the driver's help, on any GPU: right after a present returned, where most engines start the next frame,
// it says until when to sleep so the GPU is about to run out of work, and frames don't queue up. It doesn't shorten the queue of
// finished frames VSync builds: that takes a maximum frame latency of 1.
class FramePacer
{
public:
   // When to start the next frame, which can be in the past. `start_ms` and `present_ms` are the start and the present call of the frame
   // just presented, `previous_end_ms` is when the GPU finished the one before (it's still busy with the presented one, whose end is predicted).
   double GetNextStartMs(double start_ms, double present_ms, double previous_end_ms);

   // For a game that starts a frame before the last one is presented (GameFrames): each frame once the GPU finished it, and when to start the next
   // one, `queued_frames` after the last of them. 0 when it isn't known.
   void AddFrame(double start_ms, double present_ms, double end_ms);
   double GetQueuedStartMs(uint32_t queued_frames) const;

private:
   // False when the frame is none to predict from
   bool Measure(double gpu_ms, double cpu_ms, bool gpu_waited);
   double GetMarginMs() const;

   double last_start_ms = 0.0;
   double last_present_ms = 0.0;
   double last_end_ms = 0.0;
   double average_gpu_ms = 0.0;
   double average_cpu_ms = 0.0;
   double average_deviation_ms = 0.0;
};

// For a game that starts a frame while another thread presents the last one: how much later it can start and still be done when that thread takes the
// frame. FramePacer only knows the GPU's work, and a present can wait for more: FSR's frame generation for its own thread, 6 ms in a frame. That wait
// itself has to stay, as the GPU draws meanwhile. What goes is the game's: its next frame starts right after the present returned if it waited for it.
class StartDelay
{
public:
   // Once per frame, when the game's thread is ready to start one. `presented_ms`: when the last present returned.
   double GetDelayMs(double ready_ms, double presented_ms);

private:
   double delay_ms = 0.0;
   double last_ready_ms = 0.0;
   double average_interval_ms = 0.0;
   // From a present's return to the next start: the least of the last frames is of a game that waited
   double least_gap_ms = 1000.0, last_least_gap_ms = 1000.0;
   uint32_t frames = 0;
};

// Limits the frame rate by sleeping. Unlike the limit of the driver's Reflex, another tool (Display Commander) can't replace it.
class FrameLimiter
{
public:
   // Until when this frame has to wait, once per frame and always at the same point of it. 0 for an interval of 0 (no limit).
   double GetDeadlineMs(double interval_ms, double now_ms);
   void Wait(double interval_ms);

private:
   double next_ms = 0.0;
};

// Frames above the refresh rate tear, or queue up with VSync. This stays inside the VRR range (the community's formula for the limit
// Reflex sets with VSync). 0 if the rate isn't known.
constexpr float GetVrrFpsLimit(float refresh_rate)
{
   return refresh_rate - refresh_rate * refresh_rate / 3600.f;
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
