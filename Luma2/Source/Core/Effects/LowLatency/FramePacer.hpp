#pragma once

namespace Luma {
namespace Effects {
namespace LowLatency {
// All times are in ms, of this clock (QueryPerformanceCounter)
double GetTimeMs();
// The timer alone wakes up to about 0.5 ms late, so the rest is spun. At most 100 ms.
void SleepUntil(double time_ms);

// Lowers the latency without the driver's help, on any GPU: right after a present returned, where most engines start the next frame,
// it says until when to sleep so the GPU is about to run out of work, and frames don't queue up. It doesn't shorten the queue of
// finished frames VSync builds: that takes a maximum frame latency of 1.
class FramePacer
{
public:
   // When to start the next frame, which can be in the past. `start_ms` and `present_ms` are the start and the present call of the frame
   // just presented, `previous_end_ms` is when the GPU finished the one before (it's still busy with the presented one, whose end is predicted).
   double GetNextStartMs(double start_ms, double present_ms, double previous_end_ms);

private:
   double last_start_ms = 0.0;
   double last_present_ms = 0.0;
   double last_end_ms = 0.0;
   double average_gpu_ms = 0.0;
   double average_cpu_ms = 0.0;
   double average_deviation_ms = 0.0;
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
