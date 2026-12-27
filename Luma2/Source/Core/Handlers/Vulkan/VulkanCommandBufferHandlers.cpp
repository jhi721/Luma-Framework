#include "Handlers/Vulkan/VulkanCommandBufferHandlers.hpp"

#include <span>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace HeapTail = Resources::HeapTail::Vulkan;
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace MotionVectors = Effects::MotionVectors::Vulkan;
namespace Readbacks = Resources::CBufferReadback::Vulkan;
namespace Upgrades = Resources::Upgrade::Vulkan;

VkResult BeginCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo* info)
{
   Variants::OnBeginCommandBuffer(dispatch, command_buffer);
#if DEVELOPMENT
   if (dispatch.objects)
   {
      Trace::Readback::Vulkan::OnRetired(dispatch, command_buffer, 0);
      Trace::Stats::Vulkan::RecordBegin();
   }
#endif
   Live::OnBegin(dispatch, command_buffer, info->flags);
   Live::Call live(dispatch, command_buffer);
   live.Begin(info);
   const Upgrades::BeginRequest request(dispatch, command_buffer, *info);
   if (request.IsRefused())
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const HeapTail::BeginRequest heaps(dispatch, command_buffer, request.Get());
   if (dispatch.objects)
   {
      Vk::OnBegin(dispatch, command_buffer, heaps.Get());
      MotionVectors::OnBegin(dispatch, command_buffer, heaps.Get().flags);
   }
   const VkResult result = dispatch.functions.BeginCommandBuffer(command_buffer, &heaps.Get());
   if (result == VK_SUCCESS && CommandEvent<&DeviceFunctions::BeginCommandBuffer>::IsNeeded())
   {
      Notify(&GameEvents::on_begin_command_buffer, command_buffer, *info);
      ResumePass(dispatch, command_buffer);
   }
   return result;
}

VkResult EndCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (CommandEvent<&DeviceFunctions::EndCommandBuffer>::IsNeeded())
   {
      Notify(&GameEvents::on_end_command_buffer, command_buffer);
      ResumePass(dispatch, command_buffer);
   }
   Variants::OnEndCommandBuffer(dispatch, command_buffer);
   if (dispatch.objects)
      Readbacks::OnEndCommandBuffer(dispatch, command_buffer);
   const VkResult result = dispatch.functions.EndCommandBuffer(command_buffer);
   return result == VK_SUCCESS && Upgrades::IsRefused(dispatch, command_buffer) ? VK_ERROR_OUT_OF_HOST_MEMORY : result;
}

void CmdExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkCommandBuffer* secondaries)
{
   if (RunEvent<&DeviceFunctions::CmdExecuteCommands>(dispatch, command_buffer, count, secondaries))
      return;
   std::vector<VkCommandBuffer> fitting, kept;
   std::span executed(secondaries, count);
   executed = Live::ExecuteCommands(dispatch, command_buffer, executed, fitting);
   executed = Upgrades::ExecuteCommands(dispatch, command_buffer, executed, kept);
   if (executed.empty())
      return;
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Vulkan::OnExecuteCommands(dispatch, command_buffer, executed);
#endif
      Vk::OnExecuteCommands(dispatch, command_buffer, executed);
      Resources::Database::Vulkan::OnExecuteCommands(dispatch, command_buffer, executed);
      Readbacks::OnExecuteCommands(dispatch, command_buffer, executed);
#if DEVELOPMENT
      if (Trace::Readback::Vulkan::ExecuteCommands(dispatch, command_buffer, executed))
         return;
#endif
   }
   dispatch.functions.CmdExecuteCommands(command_buffer, uint32_t(executed.size()), executed.data());
}

void PostCreateCommandPool(const DeviceDispatch& dispatch, VkDevice, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks*, VkCommandPool* pool)
{
   if (dispatch.objects)
      Vk::AddCommandPool(*dispatch.objects, *pool, *info);
   Upgrades::AddCommandPool(dispatch, *pool, *info);
}

VkResult AllocateCommandBuffers(const DeviceDispatch& dispatch, VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* command_buffers)
{
   VkResult result = VK_ERROR_DEVICE_LOST;
   {
      Hooks::Scope::Guard scope; // It's the loader's export
      result = dispatch.functions.AllocateCommandBuffers(device, info, command_buffers);
   }
   if (result != VK_SUCCESS)
      return result;
   Upgrades::AddCommandBuffers(dispatch, *info, command_buffers);
   if (dispatch.objects)
      Vk::AddCommandBuffers(*dispatch.objects, *info, command_buffers);
   return result;
}

void PreFreeCommandBuffers(const DeviceDispatch& dispatch, VkDevice, VkCommandPool pool, uint32_t count, const VkCommandBuffer* command_buffers)
{
   if (dispatch.objects)
   {
#if DEVELOPMENT
      for (uint32_t i = 0; i < count; i++)
      {
         if (command_buffers[i])
            Trace::Readback::Vulkan::OnRetired(dispatch, command_buffers[i], 0);
      }
#endif
      Vk::RemoveCommandBuffers(*dispatch.objects, {command_buffers, count});
   }
   Upgrades::RemoveCommandBuffers(dispatch, pool, {command_buffers, count});
}

void PreDestroyCommandPool(const DeviceDispatch& dispatch, VkDevice, VkCommandPool pool, const VkAllocationCallbacks*)
{
   if (dispatch.objects && pool != VK_NULL_HANDLE)
   {
#if DEVELOPMENT
      Trace::Readback::Vulkan::OnRetired(dispatch, VK_NULL_HANDLE, Vk::ToId(pool));
#endif
      Vk::RemovePoolCommandBuffers(*dispatch.objects, pool);
   }
   Upgrades::RemoveCommandPool(dispatch, pool);
}

void PreResetCommandPool(const DeviceDispatch& dispatch, VkDevice, VkCommandPool pool, VkCommandPoolResetFlags)
{
   Live::OnResetPool(dispatch, pool);
   if (dispatch.objects)
      Vk::OnResetCommandPool(*dispatch.objects, pool);
}

void PreResetCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCommandBufferResetFlags)
{
   Live::OnReset(dispatch, command_buffer);
   if (dispatch.objects)
      Vk::OnResetCommandBuffer(*dispatch.objects, command_buffer);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
