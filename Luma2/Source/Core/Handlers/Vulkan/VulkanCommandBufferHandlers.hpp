#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanCommandBufferHooks.cpp: command buffers, their pools and what is submitted

namespace Luma {
namespace Handlers {
namespace Vulkan {
VkResult BeginCommandBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo* info);
VkResult EndCommandBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void CmdExecuteCommands(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkCommandBuffer* secondaries);
void PostCreateCommandPool(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks* allocator, VkCommandPool* pool);
VkResult AllocateCommandBuffers(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* command_buffers);
void PreFreeCommandBuffers(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer* command_buffers);
void PreDestroyCommandPool(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* allocator);
void PreResetCommandPool(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags);
void PreResetCommandBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCommandBufferResetFlags flags);
// These two get every call: the driver's queue has a lock of Luma's, and a lost device is reported. `from_game` is false for Luma's own and the
// libraries'.
VkResult QueueSubmit(const Hooks::Vulkan::DeviceDispatch& dispatch, bool from_game, VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence);
VkResult QueueSubmit2(const Hooks::Vulkan::DeviceDispatch& dispatch, bool from_game, VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
