#include "Effects/LowLatency/FramePacer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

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
   constexpr double MAX_FRAME_MS = 100.0; // Longer ones are loading, not a load to predict from
   if (gpu_ms <= 0.0 || gpu_ms > MAX_FRAME_MS || cpu_ms > MAX_FRAME_MS)
      return 0.0;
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
   constexpr double MIN_MARGIN_MS = 0.25; // The GPU must not wait for the CPU, that would cost frame rate
   return std::max(previous_end_ms, start_ms) + average_gpu_ms - average_cpu_ms - MIN_MARGIN_MS - average_deviation_ms;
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
