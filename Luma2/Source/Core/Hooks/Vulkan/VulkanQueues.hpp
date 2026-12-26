#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// One thread at a time may use a queue, which the game sees to for its own calls. Luma's are on the queue the game presents on, inside its
// present, so they need nothing. But a game that presents on a queue without graphics leaves Luma only its graphics queue to draw on, which another
// thread of the game can be using. And FSR's frame generation uses the game's queue when its swapchain is made and destroyed too, while another
// thread of the game can submit (DXVK's does). XeSS submits on it when it's initialized, while the game records.
//
// The lock is the innermost one: what a game holds around its calls (DXVK has a lock of its own for the queue) comes before it, and nobody waits for
// the GPU or another thread with it, but in the game's vkDeviceWaitIdle.
namespace Luma {
namespace Hooks {
namespace Vulkan {
struct GraphicsQueueUse
{
   std::atomic<bool> shared = false; // For good, from the first of those presents
   std::atomic<VkQueue> library_queue = VK_NULL_HANDLE; // See TakeTurns
   std::atomic<bool> exclusive = false; // See ExclusiveQueues
   std::atomic<uint32_t> calls = 0; // On the graphics queue, running without the lock
   std::atomic<uint32_t> other_calls = 0; // On the others
   std::recursive_mutex mutex; // Luma's work in a call of the game's can make others
};

// Around every call on a queue, the game's and Luma's. Only waits for the others while the queue is shared or a library uses it, and does nothing on
// a device whose queues all have graphics when the game has neither frame generation nor XeSS.
class QueueCall
{
public:
   enum class Kind : uint8_t
   {
      Call,
      // The game's present, on whose thread a library waits for its own ones, and Luma for the next frame's time. The library's calls in it are the
      // game's then, which has the queue to itself for its present.
      Present,
   };

   QueueCall(const DeviceDispatch& dispatch, VkQueue queue, Kind kind = Kind::Call);
   ~QueueCall();
   QueueCall(const QueueCall&) = delete;
   QueueCall& operator=(const QueueCall&) = delete;

private:
   std::atomic<uint32_t>* counted = nullptr;
   std::unique_lock<std::recursive_mutex> lock;
};

// vkQueueWaitIdle, without keeping a queue that takes turns to itself while it waits: what it waits for can need another thread
VkResult WaitIdle(const DeviceDispatch& dispatch, VkQueue queue);
// The game's vkDeviceWaitIdle, given the driver's: the game makes no other call on its queues meanwhile, so nothing it waits for can need one, and
// Luma's on another thread come after it
VkResult WaitIdle(const DeviceDispatch& dispatch, PFN_vkDeviceWaitIdle wait);
// From here on the queue's calls take turns, until EndTurns: a library uses it outside the game's presents. One queue of a device at a time.
void TakeTurns(const DeviceDispatch& dispatch, VkQueue queue);
void EndTurns(const DeviceDispatch& dispatch);

// The device's queues for this thread alone, the game's presents too: for a library's call that submits by itself, on a queue it doesn't name. Not
// inside a call on a queue. One at a time per device, whoever else takes turns.
class ExclusiveQueues
{
public:
   explicit ExclusiveQueues(const DeviceDispatch& dispatch);
   ~ExclusiveQueues();
   ExclusiveQueues(const ExclusiveQueues&) = delete;
   ExclusiveQueues& operator=(const ExclusiveQueues&) = delete;

private:
   GraphicsQueueUse* const use;
   std::unique_lock<std::recursive_mutex> lock;
};

// Whether the queue's family has no graphics
bool LacksGraphics(const DeviceDispatch& dispatch, VkQueue queue);
// The game's queue for Luma's graphics work, null when it has none. Its calls take turns from here on.
VkQueue ShareGraphicsQueue(const DeviceDispatch& dispatch);

// Whether the work the fence ends is over, after at most `timeout_ns`: it's done, or the device is lost and with it all of its work. What it uses may only
// be destroyed then.
bool IsOver(const DeviceFunctions& functions, VkDevice device, VkFence fence, uint64_t timeout_ns);

// One command buffer in a pool of its own, which vkBeginCommandBuffer resets. Neither is made when one can't be.
VkResult CreateCommandBuffer(const DeviceDispatch& dispatch, uint32_t family, VkCommandPool& pool, VkCommandBuffer& command_buffer);
// One step of a present: the command buffer (null for none), whose `wait_stage` waits for the semaphores, then `signaled` and the fence (null for none)
VkResult Submit(const DeviceDispatch& dispatch, VkQueue queue, VkCommandBuffer command_buffer, std::span<const VkSemaphore> wait_semaphores,
   VkPipelineStageFlags wait_stage, VkSemaphore signaled, VkFence fence);
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
