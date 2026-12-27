#include "Handlers/Vulkan/VulkanCopyHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
void VKAPI_CALL DetourCmdCopyImage(VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageCopy* regions)
{
   PassToHandler<&DeviceFunctions::CmdCopyImage, &Handlers::Vulkan::CmdCopyImage>(command_buffer, source, source_layout, target, target_layout, count, regions);
}

void VKAPI_CALL DetourCmdCopyImage2(VkCommandBuffer command_buffer, const VkCopyImageInfo2* info)
{
   PassToHandler<&DeviceFunctions::CmdCopyImage2, &Handlers::Vulkan::CmdCopyImage2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdBlitImage(VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageBlit* regions, VkFilter filter)
{
   PassToHandler<&DeviceFunctions::CmdBlitImage, &Handlers::Vulkan::CmdBlitImage>(command_buffer, source, source_layout, target, target_layout, count, regions, filter);
}

void VKAPI_CALL DetourCmdBlitImage2(VkCommandBuffer command_buffer, const VkBlitImageInfo2* info)
{
   PassToHandler<&DeviceFunctions::CmdBlitImage2, &Handlers::Vulkan::CmdBlitImage2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdResolveImage(VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageResolve* regions)
{
   PassToHandler<&DeviceFunctions::CmdResolveImage, &Handlers::Vulkan::CmdResolveImage>(command_buffer, source, source_layout, target, target_layout, count, regions);
}

void VKAPI_CALL DetourCmdResolveImage2(VkCommandBuffer command_buffer, const VkResolveImageInfo2* info)
{
   PassToHandler<&DeviceFunctions::CmdResolveImage2, &Handlers::Vulkan::CmdResolveImage2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdCopyBufferToImage(VkCommandBuffer command_buffer, VkBuffer source, VkImage target, VkImageLayout layout, uint32_t count, const VkBufferImageCopy* regions)
{
   PassToHandler<&DeviceFunctions::CmdCopyBufferToImage, &Handlers::Vulkan::CmdCopyBufferToImage>(command_buffer, source, target, layout, count, regions);
}

void VKAPI_CALL DetourCmdCopyBufferToImage2(VkCommandBuffer command_buffer, const VkCopyBufferToImageInfo2* info)
{
   PassToHandler<&DeviceFunctions::CmdCopyBufferToImage2, &Handlers::Vulkan::CmdCopyBufferToImage2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdCopyImageToBuffer(VkCommandBuffer command_buffer, VkImage source, VkImageLayout layout, VkBuffer target, uint32_t count, const VkBufferImageCopy* regions)
{
   PassToHandler<&DeviceFunctions::CmdCopyImageToBuffer, &Handlers::Vulkan::CmdCopyImageToBuffer>(command_buffer, source, layout, target, count, regions);
}

void VKAPI_CALL DetourCmdCopyImageToBuffer2(VkCommandBuffer command_buffer, const VkCopyImageToBufferInfo2* info)
{
   PassToHandler<&DeviceFunctions::CmdCopyImageToBuffer2, &Handlers::Vulkan::CmdCopyImageToBuffer2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdPipelineBarrier(VkCommandBuffer command_buffer, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags, uint32_t memory_count, const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images)
{
   PassToHandler<&DeviceFunctions::CmdPipelineBarrier, &Handlers::Vulkan::CmdPipelineBarrier>(command_buffer, from, to, flags, memory_count, memory, buffer_count, buffers, image_count, images);
}

void VKAPI_CALL DetourCmdPipelineBarrier2(VkCommandBuffer command_buffer, const VkDependencyInfo* info)
{
   PassToHandler<&DeviceFunctions::CmdPipelineBarrier2, &Handlers::Vulkan::CmdPipelineBarrier2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdSetEvent2(VkCommandBuffer command_buffer, VkEvent event, const VkDependencyInfo* info)
{
   PassToHandler<&DeviceFunctions::CmdSetEvent2, &Handlers::Vulkan::CmdSetEvent2>(command_buffer, event, info);
}

void VKAPI_CALL DetourCmdWaitEvents(VkCommandBuffer command_buffer, uint32_t count, const VkEvent* events, VkPipelineStageFlags from, VkPipelineStageFlags to, uint32_t memory_count, const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images)
{
   PassToHandler<&DeviceFunctions::CmdWaitEvents, &Handlers::Vulkan::CmdWaitEvents>(command_buffer, count, events, from, to, memory_count, memory, buffer_count, buffers, image_count, images);
}

void VKAPI_CALL DetourCmdWaitEvents2(VkCommandBuffer command_buffer, uint32_t count, const VkEvent* events, const VkDependencyInfo* infos)
{
   PassToHandler<&DeviceFunctions::CmdWaitEvents2, &Handlers::Vulkan::CmdWaitEvents2>(command_buffer, count, events, infos);
}

void VKAPI_CALL DetourCmdCopyBuffer(VkCommandBuffer command_buffer, VkBuffer source, VkBuffer target, uint32_t count, const VkBufferCopy* regions)
{
   HandleBefore<&DeviceFunctions::CmdCopyBuffer, &Handlers::Vulkan::PreCmdCopyBuffer>(command_buffer, source, target, count, regions);
}

void VKAPI_CALL DetourCmdCopyBuffer2(VkCommandBuffer command_buffer, const VkCopyBufferInfo2* info)
{
   HandleBefore<&DeviceFunctions::CmdCopyBuffer2, &Handlers::Vulkan::PreCmdCopyBuffer2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdUpdateBuffer(VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize size, const void* data)
{
   HandleBefore<&DeviceFunctions::CmdUpdateBuffer, &Handlers::Vulkan::PreCmdUpdateBuffer>(command_buffer, target, offset, size, data);
}

void VKAPI_CALL DetourCmdFillBuffer(VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize size, uint32_t data)
{
   HandleBefore<&DeviceFunctions::CmdFillBuffer, &Handlers::Vulkan::PreCmdFillBuffer>(command_buffer, target, offset, size, data);
}

void VKAPI_CALL DetourCmdClearColorImage(VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearColorValue* color, uint32_t count, const VkImageSubresourceRange* ranges)
{
   PassToHandler<&DeviceFunctions::CmdClearColorImage, &Handlers::Vulkan::CmdClearColorImage>(command_buffer, image, layout, color, count, ranges);
}

void VKAPI_CALL DetourCmdClearDepthStencilImage(VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value, uint32_t count, const VkImageSubresourceRange* ranges)
{
   PassToHandler<&DeviceFunctions::CmdClearDepthStencilImage, &Handlers::Vulkan::CmdClearDepthStencilImage>(command_buffer, image, layout, value, count, ranges);
}

void VKAPI_CALL DetourCmdClearAttachments(VkCommandBuffer command_buffer, uint32_t count, const VkClearAttachment* attachments, uint32_t rect_count, const VkClearRect* rects)
{
   PassToHandler<&DeviceFunctions::CmdClearAttachments, &Handlers::Vulkan::CmdClearAttachments>(command_buffer, count, attachments, rect_count, rects);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
