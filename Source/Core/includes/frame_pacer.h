#pragma once

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

// Lowers the latency without the driver's help (Reflex, Anti-Lag 2), on any graphics card: right after a present returned, where most engines start the next frame, it sleeps
// until the GPU is about to run out of work, so frames don't queue up. It doesn't shorten the queue of finished frames that VSync builds: that takes a maximum frame latency of 1.
// All times are in ms, of "GetTimeMs()".
class FramePacer
{
public:
   // Converts ticks of "QueryPerformanceCounter()"
   static double TicksToMs(uint64_t ticks)
   {
      static const double ticks_per_ms = []
      {
         LARGE_INTEGER frequency = {};
         QueryPerformanceFrequency(&frequency);
         return double(frequency.QuadPart) / 1000.0;
      }();
      return double(ticks) / ticks_per_ms;
   }

   static double GetTimeMs()
   {
      LARGE_INTEGER ticks = {};
      QueryPerformanceCounter(&ticks);
      return TicksToMs(uint64_t(ticks.QuadPart));
   }

   // Returns when to start the next frame, which can be in the past. "start_ms" and "present_ms" are the start and the present call of the frame that was just presented, "previous_end_ms" is when
   // the GPU finished the frame before it (it's still busy with the presented one, whose end is predicted).
   double GetNextStartMs(double start_ms, double present_ms, double previous_end_ms)
   {
      const double gpu_ms = previous_end_ms - (std::max)(last_end_ms, last_start_ms);
      const double cpu_ms = present_ms - start_ms;
      // The GPU could have run out of work before that frame came, so its time is only an upper bound. Taken as it is, one gap would make the next sleep longer, and that the next gap.
      const bool gpu_waited = last_end_ms < last_present_ms;
      last_end_ms = previous_end_ms;
      last_start_ms = start_ms;
      last_present_ms = present_ms;
      constexpr double MAX_FRAME_MS = 100.0; // Longer ones are loading, not a load to predict from
      if (gpu_ms <= 0.0 || gpu_ms > MAX_FRAME_MS || cpu_ms > MAX_FRAME_MS)
      {
         return 0.0;
      }
      if (average_gpu_ms <= 0.0)
      {
         average_gpu_ms = gpu_ms;
         average_cpu_ms = cpu_ms;
      }
      constexpr double SMOOTHING = 0.2;
      constexpr double MAX_DEVIATION_MS = 1.0; // Of one frame, so a single spike doesn't give the latency away
      const double deviation_ms = (std::min)(std::abs(gpu_ms - average_gpu_ms), MAX_DEVIATION_MS) + (std::min)(std::abs(cpu_ms - average_cpu_ms), MAX_DEVIATION_MS);
      average_deviation_ms = std::lerp(average_deviation_ms, deviation_ms, SMOOTHING);
      if (!gpu_waited || gpu_ms < average_gpu_ms)
      {
         average_gpu_ms = std::lerp(average_gpu_ms, gpu_ms, SMOOTHING);
      }
      average_cpu_ms = std::lerp(average_cpu_ms, cpu_ms, SMOOTHING);
      constexpr double MIN_MARGIN_MS = 0.25; // The GPU must not wait for the CPU, that would cost frame rate
      return (std::max)(previous_end_ms, start_ms) + average_gpu_ms - average_cpu_ms - MIN_MARGIN_MS - average_deviation_ms;
   }

   // The timer alone wakes up to about 0.5 ms late, so the rest is spun
   static void SleepUntil(double time_ms)
   {
      constexpr double SPIN_MS = 0.6;
      constexpr double MAX_SLEEP_MS = 100.0;
      const double sleep_ms = (std::min)(time_ms - GetTimeMs(), MAX_SLEEP_MS);
      if (sleep_ms <= 0.0)
      {
         return;
      }
      // Without it, Windows gives the thread its core back late when others keep every core busy (it nearly halved the frame rate)
      const HANDLE thread = GetCurrentThread();
      const int priority = GetThreadPriority(thread);
      SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
      if (sleep_ms > SPIN_MS)
      {
         thread_local const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS); // One for as long as the process lives
         const LARGE_INTEGER due_time = {.QuadPart = -int64_t((sleep_ms - SPIN_MS) * 10000.0)};
         if (timer && SetWaitableTimer(timer, &due_time, 0, nullptr, nullptr, FALSE))
         {
            WaitForSingleObject(timer, INFINITE);
         }
      }
      const double end_ms = (std::min)(time_ms, GetTimeMs() + SPIN_MS * 2.0);
      while (GetTimeMs() < end_ms)
      {
         YieldProcessor();
      }
      SetThreadPriority(thread, priority);
   }

private:
   double last_start_ms = 0.0, last_present_ms = 0.0, last_end_ms = 0.0;
   double average_gpu_ms = 0.0, average_cpu_ms = 0.0, average_deviation_ms = 0.0;
};

// Limits the FPS by sleeping. Unlike the limit of the driver's Reflex, another tool (e.g. Display Commander) can't replace it.
class FrameLimiter
{
public:
   // Once per frame, always at the same point of it. 0 for no limit.
   void Wait(double interval_ms)
   {
      next_ms = (std::max)(next_ms + interval_ms, FramePacer::GetTimeMs()); // A late frame doesn't get its time back later
      if (interval_ms > 0.0)
      {
         FramePacer::SleepUntil(next_ms);
      }
   }

private:
   double next_ms = 0.0;
};
