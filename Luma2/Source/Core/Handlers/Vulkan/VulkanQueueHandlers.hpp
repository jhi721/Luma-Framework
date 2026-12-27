#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Handlers {
namespace Vulkan {
// Get every call, for the queue's lock and the report of a lost device. `from_game`: not Luma's own or a library's.
VkResult QueueSubmit(const Hooks::Vulkan::DeviceDispatch& dispatch, bool from_game, VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence);
VkResult QueueSubmit2(const Hooks::Vulkan::DeviceDispatch& dispatch, bool from_game, VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
