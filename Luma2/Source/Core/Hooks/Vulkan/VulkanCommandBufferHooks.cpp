#include <span>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Handlers/Vulkan/VulkanCommandBufferHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Hooks/Vulkan/VulkanUnmovedDetours.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace MotionVectors = Effects::MotionVectors::Vulkan;

VkResult VKAPI_CALL DetourBeginCommandBuffer(VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo* info)
{
   LUMA_CONTEXT(command_buffer, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.BeginCommandBuffer(command_buffer, info);
   Variants::OnBeginCommandBuffer(*context.dispatch, command_buffer);
   LUMA_FOLLOW(LUMA_TRACE(Trace::Readback::Vulkan::OnRetired(*context.dispatch, command_buffer, 0); Trace::Stats::Vulkan::RecordBegin()))
   Live::OnBegin(*context.dispatch, command_buffer, info->flags);
   Live::Call live(context.dispatch, context.followed, command_buffer);
   live.Begin(info);
   const Upgrades::BeginRequest request(*context.dispatch, command_buffer, *info);
   if (request.IsRefused())
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const HeapTail::BeginRequest heaps(*context.dispatch, command_buffer, request.Get());
   LUMA_FOLLOW(Vk::OnBegin(*context.dispatch, command_buffer, heaps.Get());
      MotionVectors::OnBegin(*context.dispatch, command_buffer, heaps.Get().flags))
   const VkResult result = context->functions.BeginCommandBuffer(command_buffer, &heaps.Get());
   if (result == VK_SUCCESS && CommandEvent<&DeviceFunctions::BeginCommandBuffer>::IsNeeded())
   {
      Notify(&GameEvents::on_begin_command_buffer, command_buffer, *info);
      ResumePass(context, command_buffer);
   }
   return result;
}

VkResult VKAPI_CALL DetourEndCommandBuffer(VkCommandBuffer command_buffer)
{
   LUMA_CONTEXT(command_buffer, VK_ERROR_DEVICE_LOST)
   if (context.from_game && CommandEvent<&DeviceFunctions::EndCommandBuffer>::IsNeeded())
   {
      Notify(&GameEvents::on_end_command_buffer, command_buffer);
      ResumePass(context, command_buffer);
   }
   if (context.from_game)
      Variants::OnEndCommandBuffer(*context.dispatch, command_buffer);
   LUMA_FOLLOW(Readbacks::OnEndCommandBuffer(*context.dispatch, command_buffer))
   const VkResult result = context->functions.EndCommandBuffer(command_buffer);
   return result == VK_SUCCESS && context.from_game && Upgrades::IsRefused(*context.dispatch, command_buffer) ? VK_ERROR_OUT_OF_HOST_MEMORY : result;
}

void VKAPI_CALL DetourCmdExecuteCommands(VkCommandBuffer command_buffer, uint32_t count, const VkCommandBuffer* secondaries)
{
   LUMA_CONTEXT(command_buffer)
   LUMA_EVENT(CmdExecuteCommands, command_buffer, count, secondaries)
   std::vector<VkCommandBuffer> fitting, kept;
   std::span executed(secondaries, count);
   if (context.from_game)
      executed = Live::ExecuteCommands(*context.dispatch, command_buffer, executed, fitting);
   if (context.from_game)
      executed = Upgrades::ExecuteCommands(*context.dispatch, command_buffer, executed, kept);
   if (executed.empty())
      return;
   LUMA_FOLLOW(LUMA_TRACE(Trace::Vulkan::OnExecuteCommands(*context.dispatch, command_buffer, executed);)
         Vk::OnExecuteCommands(*context.dispatch, command_buffer, executed);
      Resources::Database::Vulkan::OnExecuteCommands(*context.dispatch, command_buffer, executed);
      Readbacks::OnExecuteCommands(*context.dispatch, command_buffer, executed);
      LUMA_TRACE(if (Trace::Readback::Vulkan::ExecuteCommands(*context.dispatch, command_buffer, executed)) return))
   context->functions.CmdExecuteCommands(command_buffer, uint32_t(executed.size()), executed.data());
}

VkResult VKAPI_CALL DetourCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks* allocator, VkCommandPool* pool)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.CreateCommandPool(device, info, allocator, pool);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   LUMA_FOLLOW(Vk::AddCommandPool(*context->objects, *pool, *info))
   Upgrades::AddCommandPool(*context.dispatch, *pool, *info);
   return result;
}

VkResult VKAPI_CALL DetourAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* command_buffers)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   VkResult result = VK_ERROR_DEVICE_LOST;
   {
      Scope::Guard scope; // It's the loader's export
      result = context->functions.AllocateCommandBuffers(device, info, command_buffers);
   }
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   Upgrades::AddCommandBuffers(*context.dispatch, *info, command_buffers);
   LUMA_FOLLOW(Vk::AddCommandBuffers(*context->objects, *info, command_buffers))
   return result;
}

void VKAPI_CALL DetourFreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer* command_buffers)
{
   LUMA_CONTEXT(device)
   if (context.followed)
   {
#if DEVELOPMENT
      for (uint32_t i = 0; i < count; i++)
      {
         if (command_buffers[i])
            Trace::Readback::Vulkan::OnRetired(*context.dispatch, command_buffers[i], 0);
      }
#endif
      Vk::RemoveCommandBuffers(*context->objects, {command_buffers, count});
   }
   if (context.from_game)
      Upgrades::RemoveCommandBuffers(*context.dispatch, pool, {command_buffers, count});
   context->functions.FreeCommandBuffers(device, pool, count, command_buffers);
}

void VKAPI_CALL DetourDestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.followed && pool != VK_NULL_HANDLE)
   {
      LUMA_TRACE(Trace::Readback::Vulkan::OnRetired(*context.dispatch, VK_NULL_HANDLE, Vk::ToId(pool));)
      Vk::RemovePoolCommandBuffers(*context->objects, pool);
   }
   if (context.from_game)
      Upgrades::RemoveCommandPool(*context.dispatch, pool);
   context->functions.DestroyCommandPool(device, pool, allocator);
}

VkResult VKAPI_CALL DetourResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (context.from_game)
      Live::OnResetPool(*context.dispatch, pool);
   LUMA_FOLLOW(Vk::OnResetCommandPool(*context->objects, pool))
   return context->functions.ResetCommandPool(device, pool, flags);
}

VkResult VKAPI_CALL DetourResetCommandBuffer(VkCommandBuffer command_buffer, VkCommandBufferResetFlags flags)
{
   LUMA_CONTEXT(command_buffer, VK_ERROR_DEVICE_LOST)
   if (context.from_game)
      Live::OnReset(*context.dispatch, command_buffer);
   LUMA_FOLLOW(Vk::OnResetCommandBuffer(*context->objects, command_buffer))
   return context->functions.ResetCommandBuffer(command_buffer, flags);
}

VkResult VKAPI_CALL DetourQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
   const DeviceDispatch* const dispatch = FindDeviceCached(queue);
   return dispatch ? Handlers::Vulkan::QueueSubmit(*dispatch, !Scope::IsActive(), queue, count, submits, fence) : VK_ERROR_DEVICE_LOST;
}

VkResult VKAPI_CALL DetourQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence)
{
   const DeviceDispatch* const dispatch = FindDeviceCached(queue);
   return dispatch ? Handlers::Vulkan::QueueSubmit2(*dispatch, !Scope::IsActive(), queue, count, submits, fence) : VK_ERROR_DEVICE_LOST;
}

VkResult VKAPI_CALL DetourQueueBindSparse(VkQueue queue, uint32_t count, const VkBindSparseInfo* binds, VkFence fence)
{
   LUMA_CONTEXT(queue, VK_ERROR_DEVICE_LOST)
   const QueueCall call(*context.dispatch, queue);
   return context->functions.QueueBindSparse(queue, count, binds, fence);
}

VkResult VKAPI_CALL DetourQueueWaitIdle(VkQueue queue)
{
   LUMA_CONTEXT(queue, VK_ERROR_DEVICE_LOST)
   return WaitIdle(*context.dispatch, queue);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
