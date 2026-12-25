#include "Hooks/Vulkan/VulkanQueues.hpp"

#include <algorithm>
#include <thread>
#include <utility>
#include <vector>

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
void WaitForCalls(const std::atomic<uint32_t>& calls)
{
   while (calls.load() != 0)
      std::this_thread::yield();
}
} // namespace

QueueCall::QueueCall(const DeviceDispatch& dispatch, VkQueue queue, Kind kind)
{
   GraphicsQueueUse* const use = dispatch.graphics_queue_use.get();
   if (!use || queue == VK_NULL_HANDLE)
      return;
   const bool is_graphics = queue == dispatch.graphics_queue;
   while (true)
   {
      // Counted before the others are read: who sets them does so before it reads the count, so one of the two sees the other
      counted = is_graphics ? &use->calls : &use->other_calls;
      counted->fetch_add(1);
      const bool exclusive = use->exclusive.load();
      if (!exclusive && !(is_graphics && use->shared.load()) && !(kind == Kind::Call && use->library_queue.load() == queue))
         return;
      std::exchange(counted, nullptr)->fetch_sub(1);
      if (!exclusive || kind == Kind::Call)
         break;
      // Without the lock: a library's threads that the present waits for need it for their own calls
      use->exclusive.wait(true);
   }
   lock = std::unique_lock(use->mutex);
}

QueueCall::~QueueCall()
{
   if (counted)
      counted->fetch_sub(1);
}

VkResult WaitIdle(const DeviceDispatch& dispatch, VkQueue queue)
{
   const DeviceFunctions& functions = dispatch.functions;
   const VkFenceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence = VK_NULL_HANDLE;
   if (!dispatch.graphics_queue_use || functions.CreateFence(dispatch.device, &info, nullptr, &fence) != VK_SUCCESS)
   {
      const QueueCall call(dispatch, queue);
      return functions.QueueWaitIdle(queue);
   }
   VkResult result;
   {
      const QueueCall call(dispatch, queue);
      result = functions.QueueSubmit(queue, 0, nullptr, fence);
   }
   if (result == VK_SUCCESS)
      result = functions.WaitForFences(dispatch.device, 1, &fence, VK_TRUE, UINT64_MAX);
   functions.DestroyFence(dispatch.device, fence, nullptr);
   return result;
}

VkResult WaitIdle(const DeviceDispatch& dispatch, PFN_vkDeviceWaitIdle wait)
{
   const VkQueue used = dispatch.graphics_queue_use ? dispatch.graphics_queue_use->library_queue.load() : VkQueue(VK_NULL_HANDLE);
   const QueueCall call(dispatch, used != VK_NULL_HANDLE ? used : dispatch.graphics_queue);
   return wait(dispatch.device);
}

void TakeTurns(const DeviceDispatch& dispatch, VkQueue queue)
{
   if (!dispatch.graphics_queue_use)
      return;
   GraphicsQueueUse& use = *dispatch.graphics_queue_use;
   use.library_queue = queue;
   WaitForCalls(use.calls);
   WaitForCalls(use.other_calls);
}

void EndTurns(const DeviceDispatch& dispatch)
{
   if (dispatch.graphics_queue_use)
      dispatch.graphics_queue_use->library_queue = VK_NULL_HANDLE;
}

ExclusiveQueues::ExclusiveQueues(const DeviceDispatch& dispatch) : use(dispatch.graphics_queue_use.get())
{
   if (!use)
      return;
   use->exclusive = true;
   // Without the lock, which the calls that are already waited for can need
   WaitForCalls(use->calls);
   WaitForCalls(use->other_calls);
   lock = std::unique_lock(use->mutex);
}

ExclusiveQueues::~ExclusiveQueues()
{
   if (!use)
      return;
   use->exclusive = false;
   use->exclusive.notify_all();
}

bool LacksGraphics(const DeviceDispatch& dispatch, VkQueue queue)
{
   const uint32_t family = FindQueueFamily(queue);
   return std::ranges::contains(dispatch.creation.compute_families, family) || std::ranges::contains(dispatch.creation.other_families, family);
}

VkQueue ShareGraphicsQueue(const DeviceDispatch& dispatch)
{
   if (!dispatch.graphics_queue_use || dispatch.graphics_queue == VK_NULL_HANDLE)
      return VK_NULL_HANDLE;
   GraphicsQueueUse& use = *dispatch.graphics_queue_use;
   if (!use.shared.exchange(true))
      WaitForCalls(use.calls);
   return dispatch.graphics_queue;
}

bool IsOver(const DeviceFunctions& functions, VkDevice device, VkFence fence, uint64_t timeout_ns)
{
   const VkResult result = functions.WaitForFences(device, 1, &fence, VK_TRUE, timeout_ns);
   return result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST;
}

VkResult CreateCommandBuffer(const DeviceDispatch& dispatch, uint32_t family, VkCommandPool& pool, VkCommandBuffer& command_buffer)
{
   const VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
   VkCommandPool created = VK_NULL_HANDLE;
   if (const VkResult result = dispatch.functions.CreateCommandPool(dispatch.device, &pool_info, nullptr, &created); result != VK_SUCCESS)
      return result;
   const VkCommandBufferAllocateInfo allocate = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = created, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   if (const VkResult result = dispatch.functions.AllocateCommandBuffers(dispatch.device, &allocate, &command_buffer); result != VK_SUCCESS)
   {
      dispatch.functions.DestroyCommandPool(dispatch.device, created, nullptr);
      return result;
   }
   pool = created;
   return VK_SUCCESS;
}

VkResult Submit(const DeviceDispatch& dispatch, VkQueue queue, VkCommandBuffer command_buffer, std::span<const VkSemaphore> wait_semaphores,
   VkPipelineStageFlags wait_stage, VkSemaphore signaled, VkFence fence)
{
   thread_local std::vector<VkPipelineStageFlags> stages; // Several times a present: its memory stays
   stages.assign(wait_semaphores.size(), wait_stage);
   const VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .waitSemaphoreCount = uint32_t(wait_semaphores.size()),
      .pWaitSemaphores = wait_semaphores.data(),
      .pWaitDstStageMask = stages.data(),
      .commandBufferCount = command_buffer != VK_NULL_HANDLE ? 1u : 0u,
      .pCommandBuffers = &command_buffer,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &signaled,
   };
   const QueueCall call(dispatch, queue);
   return dispatch.functions.QueueSubmit(queue, 1, &submit, fence);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
