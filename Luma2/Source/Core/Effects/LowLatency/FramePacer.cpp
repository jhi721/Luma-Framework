#include "Effects/LowLatency/FramePacer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>

#include <Windows.h>

namespace Luma {
namespace Effects {
namespace LowLatency {
double GetTimeMs()
{
   static const double TICKS_PER_MS = [] {
      LARGE_INTEGER frequency = {};
      QueryPerformanceFrequency(&frequency);
      return double(frequency.QuadPart) / 1000.0;
   }();
   LARGE_INTEGER ticks = {};
   QueryPerformanceCounter(&ticks);
   return double(ticks.QuadPart) / TICKS_PER_MS;
}

void SleepUntil(double time_ms)
{
   constexpr double SPIN_MS = 0.6;
   constexpr double MAX_SLEEP_MS = 100.0;
   const double sleep_ms = std::min(time_ms - GetTimeMs(), MAX_SLEEP_MS);
   if (sleep_ms <= 0.0)
      return;
   // Without it, Windows gives the thread its core back late when others keep every core busy (it nearly halved the frame rate)
   const HANDLE thread = GetCurrentThread();
   const int priority = GetThreadPriority(thread);
   SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
   if (sleep_ms > SPIN_MS)
   {
      // One for as long as the process lives
      thread_local const HANDLE TIMER = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      const LARGE_INTEGER due_time = {.QuadPart = -int64_t((sleep_ms - SPIN_MS) * 10000.0)};
      if (TIMER && SetWaitableTimer(TIMER, &due_time, 0, nullptr, nullptr, FALSE))
         WaitForSingleObject(TIMER, INFINITE);
   }
   const double end_ms = std::min(time_ms, GetTimeMs() + SPIN_MS * 2.0);
   while (GetTimeMs() < end_ms)
      YieldProcessor();
   SetThreadPriority(thread, priority);
}

double GetMedian(std::vector<double>& values)
{
   if (values.empty())
      return 0.0;
   const auto middle = values.begin() + ptrdiff_t(values.size() / 2);
   std::ranges::nth_element(values, middle);
   return *middle;
}

bool FramePacer::Measure(double gpu_ms, double cpu_ms, bool gpu_waited)
{
   constexpr double MAX_FRAME_MS = 100.0; // Longer ones are loading, not a load to predict from
   if (gpu_ms <= 0.0 || gpu_ms > MAX_FRAME_MS || cpu_ms > MAX_FRAME_MS)
      return false;
   if (average_gpu_ms <= 0.0)
   {
      average_gpu_ms = gpu_ms;
      average_cpu_ms = cpu_ms;
   }
   constexpr double SMOOTHING = 0.2;
   constexpr double MAX_DEVIATION_MS = 1.0; // Of one frame, so a single spike doesn't give the latency away
   const double deviation_ms = std::min(std::abs(gpu_ms - average_gpu_ms), MAX_DEVIATION_MS) + std::min(std::abs(cpu_ms - average_cpu_ms), MAX_DEVIATION_MS);
   average_deviation_ms = std::lerp(average_deviation_ms, deviation_ms, SMOOTHING);
   if (!gpu_waited || gpu_ms < average_gpu_ms)
      average_gpu_ms = std::lerp(average_gpu_ms, gpu_ms, SMOOTHING);
   average_cpu_ms = std::lerp(average_cpu_ms, cpu_ms, SMOOTHING);
   return true;
}

double FramePacer::GetMarginMs() const
{
   constexpr double MIN_MARGIN_MS = 0.25; // The GPU must not wait for the CPU, that would cost frame rate
   return MIN_MARGIN_MS + average_deviation_ms;
}

double FramePacer::GetNextStartMs(double start_ms, double present_ms, double previous_end_ms)
{
   const double gpu_ms = previous_end_ms - std::max(last_end_ms, last_start_ms);
   const double cpu_ms = present_ms - start_ms;
   // The GPU could have run out of work before that frame came, so its time is only an upper bound. Taken as it is, one gap would make
   // the next sleep longer, and that the next gap.
   const bool gpu_waited = last_end_ms < last_present_ms;
   last_end_ms = previous_end_ms;
   last_start_ms = start_ms;
   last_present_ms = present_ms;
   if (!Measure(gpu_ms, cpu_ms, gpu_waited))
      return 0.0;
   return std::max(previous_end_ms, start_ms) + average_gpu_ms - average_cpu_ms - GetMarginMs();
}

void FramePacer::AddFrame(double start_ms, double present_ms, double end_ms)
{
   const bool gpu_waited = last_end_ms < present_ms;
   const double gpu_ms = end_ms - std::max(last_end_ms, start_ms);
   last_start_ms = start_ms;
   last_present_ms = present_ms;
   last_end_ms = end_ms;
   Measure(gpu_ms, present_ms - start_ms, gpu_waited);
}

double FramePacer::GetQueuedStartMs(uint32_t queued_frames) const
{
   return average_gpu_ms > 0.0 ? last_end_ms + average_gpu_ms * queued_frames - average_cpu_ms - GetMarginMs() : 0.0;
}

double StartDelay::GetDelayMs(double ready_ms, double presented_ms)
{
   const double interval_ms = ready_ms - std::exchange(last_ready_ms, ready_ms);
   const double gap_ms = ready_ms - presented_ms;
   constexpr double MAX_FRAME_MS = 100.0; // Longer ones are loading
   if (interval_ms > MAX_FRAME_MS || gap_ms < 0.0 || gap_ms > MAX_FRAME_MS)
   {
      *this = {};
      last_ready_ms = ready_ms;
      return 0.0;
   }
   constexpr double SMOOTHING = 0.05;
   average_interval_ms = (average_interval_ms > 0.0 ? std::lerp(average_interval_ms, interval_ms, SMOOTHING) : interval_ms);
   constexpr uint32_t WINDOW = 120;
   least_gap_ms = std::min(least_gap_ms, gap_ms);
   if (++frames % WINDOW == 0)
      last_least_gap_ms = std::exchange(least_gap_ms, gap_ms);
   // Slowly later while the game still waits, and back by most of what it came too late: that time is lost
   constexpr double WAITED_MS = 0.3, STEP_MS = 0.05, BACK = 0.8, MAX_BACK_MS = 1.0, MAX_PART = 0.95;
   const double late_ms = gap_ms - std::min(least_gap_ms, last_least_gap_ms);
   delay_ms += (late_ms < WAITED_MS ? STEP_MS : -std::min(late_ms * BACK, MAX_BACK_MS));
   delay_ms = std::clamp(delay_ms, 0.0, average_interval_ms * MAX_PART);
   return delay_ms;
}

double FrameLimiter::GetDeadlineMs(double interval_ms, double now_ms)
{
   next_ms = std::max(next_ms + interval_ms, now_ms); // A late frame doesn't get its time back later
   return interval_ms > 0.0 ? next_ms : 0.0;
}

void FrameLimiter::Wait(double interval_ms)
{
   SleepUntil(GetDeadlineMs(interval_ms, GetTimeMs()));
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
