#include "Effects/FrameGeneration/Vulkan/VulkanFrameStarts.hpp"

#include <chrono>
#include <cmath>
#include <utility>

#include <Windows.h>

#include "Effects/LowLatency/FramePacer.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace Vulkan {
#if DEVELOPMENT
namespace {
constexpr double SMOOTHING = 0.05;
} // namespace
#endif

void FrameStarts::AddPresent(const Present& present)
{
   {
      std::scoped_lock lock(mutex);
      // The provider's IDs can skip some, and a frame that the game gave up is never presented
      while (!started.empty() && started.front() <= present.frame_id)
         started.pop_front();
      presented.push_back(present);
   }
   changed.notify_all();
   if (!watcher.joinable())
      watcher = std::thread(&FrameStarts::Watch, this);
}

void FrameStarts::Pause()
{
   if (!watcher.joinable())
      return;
   {
      std::scoped_lock lock(mutex);
      if (presented.empty() && last_end_ms == 0.0)
         return;
      Clear();
   }
   changed.notify_all();
}

void FrameStarts::Stop()
{
   if (!watcher.joinable())
      return;
   {
      std::scoped_lock lock(mutex);
      stops = true;
      Clear();
   }
   changed.notify_all();
   watcher.join();
   std::scoped_lock lock(mutex);
   stops = false;
}

void FrameStarts::Clear()
{
   presented.clear();
   pauses++;
   is_late = false;
   last_end_ms = 0.0;
#if DEVELOPMENT
   queue_ms = 0.0;
#endif
}

void FrameStarts::Watch()
{
   constexpr uint64_t STOP_INTERVAL_NS = 10'000'000;
   constexpr uint32_t MAX_INTERVALS = 200;
   // It has to wake up at once for the times to be right, and does next to nothing
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
   std::unique_lock lock(mutex);
   for (uint32_t intervals = 0;;)
   {
      changed.wait(lock, [&] { return stops || !presented.empty(); });
      if (stops)
         return;
      const Present present = presented.front();
      const uint32_t before = pauses;
      lock.unlock();
      const VkSemaphoreWaitInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &present.semaphore, .pValues = &present.value};
      const VkResult result = dispatch.functions.WaitSemaphores(dispatch.device, &info, STOP_INTERVAL_NS);
      const double end_ms = LowLatency::GetTimeMs();
      lock.lock();
      if (stops)
         return;
      if (pauses != before)
      {
         intervals = 0;
         continue;
      }
      if (result == VK_TIMEOUT && ++intervals < MAX_INTERVALS)
         continue;
      intervals = 0;
      presented.pop_front();
      if (result == VK_SUCCESS)
      {
         is_late = false;
         [[maybe_unused]] const double free_ms = std::exchange(last_end_ms, end_ms);
#if DEVELOPMENT
         if (free_ms > 0.0 && present.submit_ms > 0.0)
            queue_ms = std::lerp(queue_ms.load(), free_ms - present.submit_ms, SMOOTHING);
#endif
      }
      else
         Log::Warning("FG: a frame's end isn't known, the wait for it failed ({})", int32_t(result));
      changed.notify_all();
   }
}

void FrameStarts::Wait()
{
   constexpr std::chrono::milliseconds MAX_WAIT(100);
#if DEVELOPMENT
   const double called_ms = LowLatency::GetTimeMs();
#endif
   {
      std::unique_lock lock(mutex);
      // Only for presents that were made: the next one can need the thread that waits here
      if (last_end_ms > 0.0 && !is_late)
         is_late = !changed.wait_for(lock, MAX_WAIT, [&] { return presented.empty() || started.size() + presented.size() <= 1; });
   }
#if DEVELOPMENT
   wait_ms = std::lerp(wait_ms.load(), LowLatency::GetTimeMs() - called_ms, SMOOTHING);
#endif
}

void FrameStarts::AddStart(uint64_t frame_id)
{
   constexpr size_t MAX_STARTED = 4; // More than a game has: the oldest ones were given up
   std::scoped_lock lock(mutex);
   if (started.size() >= MAX_STARTED)
      started.pop_front();
   started.push_back(frame_id);
}
} // namespace Vulkan
} // namespace FG
} // namespace Effects
} // namespace Luma
