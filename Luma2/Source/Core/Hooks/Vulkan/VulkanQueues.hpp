#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// One thread at a time may use a queue. Luma's calls are inside the game's present, on its queue, except when:
// - the game presents on a queue without graphics, and Luma draws on its graphics queue
// - FSR's frame generation makes or destroys its swapchain, while another thread submits (DXVK)
// - XeSS is initialized, while the game records
// Lock order: innermost, after the game's own. Never held while waiting for the GPU or another thread, except in the
// game's vkDeviceWaitIdle.
namespace Luma {
namespace Hooks {
namespace Vulkan {
struct GraphicsQueueUse
{
   std::atomic<bool> shared = false; // For good, from ShareGraphicsQueue on
   std::atomic<VkQueue> library_queue = VK_NULL_HANDLE; // See TakeTurns
   std::atomic<bool> exclusive = false; // See ExclusiveQueues
   std::atomic<uint32_t> calls = 0; // On the graphics queue, running without the lock
   std::atomic<uint32_t> other_calls = 0; // On the others
   std::recursive_mutex mutex; // Luma's work in a call of the game's can make others
};

// Around every call on a queue, the game's and Luma's. Only waits while the queue is shared or a library uses it.
class QueueCall
{
public:
   enum class Kind : uint8_t
   {
      Call,
      // The game's present. Takes no turns with a library, whose threads it waits for.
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

// vkQueueWaitIdle, without holding a queue that takes turns: what it waits for can need another thread
VkResult WaitIdle(const DeviceDispatch& dispatch, VkQueue queue);
// The game's vkDeviceWaitIdle. Holds the queue: the game may make no other queue call meanwhile.
VkResult WaitIdle(const DeviceDispatch& dispatch, PFN_vkDeviceWaitIdle wait);
// The queue's calls take turns until EndTurns: a library uses it outside the game's presents. One queue per device.
void TakeTurns(const DeviceDispatch& dispatch, VkQueue queue);
void EndTurns(const DeviceDispatch& dispatch);

// The queues for this thread alone, for a library that doesn't name the one it submits on.
// Not inside a call on a queue. One at a time per device.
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

bool LacksGraphics(const DeviceDispatch& dispatch, VkQueue queue);
// The game's queue for Luma's graphics work, null when it has none. Its calls take turns from here on.
VkQueue ShareGraphicsQueue(const DeviceDispatch& dispatch);

// Whether the fence's work is done, or lost with the device. What it uses may only be destroyed then.
bool IsOver(const DeviceFunctions& functions, VkDevice device, VkFence fence, uint64_t timeout_ns);

// One command buffer in its own pool, which vkBeginCommandBuffer resets. Makes both or neither.
VkResult CreateCommandBuffer(const DeviceDispatch& dispatch, uint32_t family, VkCommandPool& pool, VkCommandBuffer& command_buffer);
// One step of a present. `command_buffer` and `fence` can be null, `wait_stage` is what waits for the semaphores.
VkResult Submit(const DeviceDispatch& dispatch, VkQueue queue, VkCommandBuffer command_buffer, std::span<const VkSemaphore> wait_semaphores,
   VkPipelineStageFlags wait_stage, VkSemaphore signaled, VkFence fence);
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
