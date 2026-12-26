#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanCommandBufferHooks.cpp: command buffers, their pools and what is submitted

namespace Luma {
namespace Handlers {
namespace Vulkan {
// These two get every call: the driver's queue has a lock of Luma's, and a lost device is reported. `from_game` is false for Luma's own and the
// libraries'.
VkResult QueueSubmit(const Hooks::Vulkan::DeviceDispatch& dispatch, bool from_game, VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence);
VkResult QueueSubmit2(const Hooks::Vulkan::DeviceDispatch& dispatch, bool from_game, VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
