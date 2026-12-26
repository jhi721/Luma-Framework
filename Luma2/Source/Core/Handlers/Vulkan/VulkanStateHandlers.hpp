#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanStateHooks.cpp: push constants, dynamic states, vertex and index buffers, and queries

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PreCmdSetBlendConstants(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const float* constants);
void PreCmdSetDepthTestEnable(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetCullMode(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCullModeFlags mode);
void PreCmdSetLineWidth(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, float width);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
