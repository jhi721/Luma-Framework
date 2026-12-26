#include "Handlers/Vulkan/VulkanCommandBufferHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
VkResult VKAPI_CALL DetourBeginCommandBuffer(VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo* info)
{
   return PassToHandler<&DeviceFunctions::BeginCommandBuffer, &Handlers::Vulkan::BeginCommandBuffer>(command_buffer, info);
}

VkResult VKAPI_CALL DetourEndCommandBuffer(VkCommandBuffer command_buffer)
{
   return PassToHandler<&DeviceFunctions::EndCommandBuffer, &Handlers::Vulkan::EndCommandBuffer>(command_buffer);
}

void VKAPI_CALL DetourCmdExecuteCommands(VkCommandBuffer command_buffer, uint32_t count, const VkCommandBuffer* secondaries)
{
   PassToHandler<&DeviceFunctions::CmdExecuteCommands, &Handlers::Vulkan::CmdExecuteCommands>(command_buffer, count, secondaries);
}

VkResult VKAPI_CALL DetourCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks* allocator, VkCommandPool* pool)
{
   return HandleAfter<&DeviceFunctions::CreateCommandPool, &Handlers::Vulkan::PostCreateCommandPool>(device, info, allocator, pool);
}

VkResult VKAPI_CALL DetourAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* command_buffers)
{
   return PassToHandler<&DeviceFunctions::AllocateCommandBuffers, &Handlers::Vulkan::AllocateCommandBuffers>(device, info, command_buffers);
}

void VKAPI_CALL DetourFreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer* command_buffers)
{
   HandleBefore<&DeviceFunctions::FreeCommandBuffers, &Handlers::Vulkan::PreFreeCommandBuffers>(device, pool, count, command_buffers);
}

void VKAPI_CALL DetourDestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyCommandPool, &Handlers::Vulkan::PreDestroyCommandPool>(device, pool, allocator);
}

VkResult VKAPI_CALL DetourResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
   return HandleBefore<&DeviceFunctions::ResetCommandPool, &Handlers::Vulkan::PreResetCommandPool>(device, pool, flags);
}

VkResult VKAPI_CALL DetourResetCommandBuffer(VkCommandBuffer command_buffer, VkCommandBufferResetFlags flags)
{
   return HandleBefore<&DeviceFunctions::ResetCommandBuffer, &Handlers::Vulkan::PreResetCommandBuffer>(command_buffer, flags);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
