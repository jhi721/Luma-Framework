#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace Vulkan {
// Holds a frame's start back until DLSS-G has read the inputs of the frames before it, all but one that can still be on its way.
// It reads them after the game's work, at its semaphore's value, so that is when the GPU is free for the next frame. A thread waits for each of them, as a
// semaphore doesn't tell when it got its value.
class FrameStarts
{
public:
   struct Present
   {
      uint64_t frame_id = 0;
#if DEVELOPMENT
      double submit_ms = 0.0; // The frame's first submission, 0 when it isn't known
#endif
      VkSemaphore semaphore = VK_NULL_HANDLE;
      uint64_t value = 0;
   };

   explicit FrameStarts(const Hooks::Vulkan::DeviceDispatch& dispatch) : dispatch(dispatch) {} // It lives longer than this

   ~FrameStarts() { Stop(); }

   FrameStarts(const FrameStarts&) = delete;
   FrameStarts& operator=(const FrameStarts&) = delete;

   // ---- The thread that presents the provider's swapchain, or destroys it ----

   // After it, before the next start. The first one starts the thread.
   void AddPresent(const Present& present);
   // After a present with nothing to wait for: ends a frame's wait, until the next AddPresent
   void Pause();
   // The same before the semaphore can go. Ends the thread too, which can take 10 ms.
   void Stop();

   // ---- The one that starts a frame, which can be another ----

   // At most 100 ms, without a lock that the presents need
   void Wait();
   // Then: the frame starts now
   void AddStart(uint64_t frame_id);

#if DEVELOPMENT
   // ---- Any thread: averages of the last frames ----

   double GetWaitMs() const { return wait_ms; }

   // From a frame's first submission to the end of the frame before it, negative when that was over
   double GetQueueMs() const { return queue_ms; }
#endif

private:
   void Watch();
   void Clear(); // With the mutex

   const Hooks::Vulkan::DeviceDispatch& dispatch;
   std::thread watcher;
#if DEVELOPMENT
   std::atomic<double> wait_ms = 0.0;
   std::atomic<double> queue_ms = 0.0;
#endif

   std::mutex mutex; // Of the rest. Never held while waiting for the GPU.
   std::condition_variable changed; // A present or an end came, or Stop
   bool stops = false;
   uint32_t pauses = 0; // The end that the thread waited for meanwhile doesn't count
   std::deque<uint64_t> started; // The IDs of those not presented yet
   std::deque<Present> presented; // Those not read yet, oldest first
   bool is_late = false; // A wait timed out, and nothing was read since
   double last_end_ms = 0.0; // 0 without one
};
} // namespace Vulkan
} // namespace FG
} // namespace Effects
} // namespace Luma
