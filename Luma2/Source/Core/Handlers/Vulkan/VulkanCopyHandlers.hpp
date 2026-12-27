#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanCopyHooks.cpp: copies, clears and barriers

namespace Luma {
namespace Handlers {
namespace Vulkan {
// The Pre functions that return a bool return true to keep the call from the driver, when an event of the game took its place
void CmdCopyImage(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageCopy* regions);
void CmdCopyImage2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyImageInfo2* info);
void CmdBlitImage(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageBlit* regions, VkFilter filter);
void CmdBlitImage2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBlitImageInfo2* info);
void CmdResolveImage(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageResolve* regions);
void CmdResolveImage2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkResolveImageInfo2* info);
void CmdCopyBufferToImage(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer source, VkImage target, VkImageLayout layout, uint32_t count, const VkBufferImageCopy* regions);
void CmdCopyBufferToImage2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyBufferToImageInfo2* info);
void CmdCopyImageToBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout layout, VkBuffer target, uint32_t count, const VkBufferImageCopy* regions);
void CmdCopyImageToBuffer2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyImageToBufferInfo2* info);
void CmdPipelineBarrier(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags, uint32_t memory_count, const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images);
void CmdPipelineBarrier2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDependencyInfo* info);
void CmdSetEvent2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkEvent event, const VkDependencyInfo* info);
void CmdWaitEvents(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkEvent* events, VkPipelineStageFlags from, VkPipelineStageFlags to, uint32_t memory_count, const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images);
void CmdWaitEvents2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkEvent* events, const VkDependencyInfo* infos);
bool PreCmdCopyBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer source, VkBuffer target, uint32_t count, const VkBufferCopy* regions);
bool PreCmdCopyBuffer2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyBufferInfo2* info);
bool PreCmdUpdateBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize size, const void* data);
void PreCmdFillBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize& size, uint32_t data);
void CmdClearColorImage(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearColorValue* color, uint32_t count, const VkImageSubresourceRange* ranges);
void CmdClearDepthStencilImage(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value, uint32_t count, const VkImageSubresourceRange* ranges);
void CmdClearAttachments(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkClearAttachment* attachments, uint32_t rect_count, const VkClearRect* rects);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
