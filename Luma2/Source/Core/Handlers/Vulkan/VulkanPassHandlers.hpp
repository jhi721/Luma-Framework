#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanPassHooks.cpp: render passes and dynamic rendering

namespace Luma {
namespace Handlers {
namespace Vulkan {
void CmdBeginRenderPass(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderPassBeginInfo* info, VkSubpassContents contents);
void CmdBeginRenderPass2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderPassBeginInfo* info, const VkSubpassBeginInfo* subpass);
void PreCmdNextSubpass(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSubpassContents contents);
void PreCmdNextSubpass2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSubpassBeginInfo* begin, const VkSubpassEndInfo* end);
void PostCmdEndRenderPass(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void PostCmdEndRenderPass2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSubpassEndInfo* end);
void CmdBeginRendering(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInfo* info);
void PostCmdEndRendering(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void PostCmdEndRendering2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingEndInfoKHR* info);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
