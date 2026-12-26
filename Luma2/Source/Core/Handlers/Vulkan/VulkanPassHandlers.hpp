#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanPassHooks.cpp: render passes and dynamic rendering

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PreCmdNextSubpass(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSubpassContents contents);
void PreCmdNextSubpass2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSubpassBeginInfo* begin, const VkSubpassEndInfo* end);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
