#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanMemoryHooks.cpp: buffers, their views and memory

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PostCreateBufferView(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkBufferViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkBufferView* view);
void PreDestroyBufferView(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkBufferView view, const VkAllocationCallbacks* allocator);
// `caller` is the call's return address
void PreUnmapMemory(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDeviceMemory memory, const void* caller);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
