#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanCopyHooks.cpp: copies, clears and barriers

namespace Luma {
namespace Handlers {
namespace Vulkan {
void CmdCopyImage(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageCopy* regions);
void CmdCopyImage2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyImageInfo2* info);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
