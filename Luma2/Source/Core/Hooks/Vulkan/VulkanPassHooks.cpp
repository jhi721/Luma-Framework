#include "Handlers/Vulkan/VulkanPassHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
void VKAPI_CALL DetourCmdBeginRenderPass(VkCommandBuffer command_buffer, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
{
   PassToHandler<&DeviceFunctions::CmdBeginRenderPass, &Handlers::Vulkan::CmdBeginRenderPass>(command_buffer, info, contents);
}

void VKAPI_CALL DetourCmdBeginRenderPass2(VkCommandBuffer command_buffer, const VkRenderPassBeginInfo* info, const VkSubpassBeginInfo* subpass)
{
   PassToHandler<&DeviceFunctions::CmdBeginRenderPass2, &Handlers::Vulkan::CmdBeginRenderPass2>(command_buffer, info, subpass);
}

void VKAPI_CALL DetourCmdNextSubpass(VkCommandBuffer command_buffer, VkSubpassContents contents)
{
   HandleBefore<&DeviceFunctions::CmdNextSubpass, &Handlers::Vulkan::PreCmdNextSubpass>(command_buffer, contents);
}

void VKAPI_CALL DetourCmdNextSubpass2(VkCommandBuffer command_buffer, const VkSubpassBeginInfo* begin, const VkSubpassEndInfo* end)
{
   HandleBefore<&DeviceFunctions::CmdNextSubpass2, &Handlers::Vulkan::PreCmdNextSubpass2>(command_buffer, begin, end);
}

void VKAPI_CALL DetourCmdEndRenderPass(VkCommandBuffer command_buffer)
{
   HandleAfter<&DeviceFunctions::CmdEndRenderPass, &Handlers::Vulkan::PostCmdEndRenderPass>(command_buffer);
}

void VKAPI_CALL DetourCmdEndRenderPass2(VkCommandBuffer command_buffer, const VkSubpassEndInfo* end)
{
   HandleAfter<&DeviceFunctions::CmdEndRenderPass2, &Handlers::Vulkan::PostCmdEndRenderPass2>(command_buffer, end);
}

void VKAPI_CALL DetourCmdBeginRendering(VkCommandBuffer command_buffer, const VkRenderingInfo* info)
{
   PassToHandler<&DeviceFunctions::CmdBeginRendering, &Handlers::Vulkan::CmdBeginRendering>(command_buffer, info);
}

void VKAPI_CALL DetourCmdEndRendering(VkCommandBuffer command_buffer)
{
   HandleAfter<&DeviceFunctions::CmdEndRendering, &Handlers::Vulkan::PostCmdEndRendering>(command_buffer);
}

void VKAPI_CALL DetourCmdEndRendering2(VkCommandBuffer command_buffer, const VkRenderingEndInfoKHR* info)
{
   HandleAfter<&DeviceFunctions::CmdEndRendering2, &Handlers::Vulkan::PostCmdEndRendering2>(command_buffer, info);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
