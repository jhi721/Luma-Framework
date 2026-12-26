#pragma once

#include <functional>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

// Of VulkanDrawHooks.cpp: draws, dispatches and rays

namespace Luma {
namespace Handlers {
namespace Vulkan {
void CmdDraw(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance);
void CmdDrawIndexed(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, int32_t vertex_offset, uint32_t first_instance);
void CmdDispatch(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z);

// ---- For the detours that still do their work themselves ----

// Runs `original` with the game's events and what the features do around a draw or a dispatch, of a device with `objects`
void HandleCall(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Tracking::Vulkan::Call& call, const std::function<void()>& original);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
