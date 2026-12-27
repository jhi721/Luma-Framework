#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanMemoryHooks.cpp: buffers, their views and memory

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PostCreateBufferView(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkBufferViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkBufferView* view);
void PreDestroyBufferView(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkBufferView view, const VkAllocationCallbacks* allocator);
void FreeMemory(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* allocator);
VkResult AllocateMemory(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory);
void DestroyBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator);
VkResult CreateBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer);
void GetDeviceBufferMemoryRequirements(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkDeviceBufferMemoryRequirements* info, VkMemoryRequirements2* requirements);
VkResult BindBufferMemory(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset);
VkResult BindBufferMemory2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkBindBufferMemoryInfo* infos);
// `is_middleware` of the next four: a call of a super resolution or frame generation library, whose mappings aren't the game's
VkResult MapMemory(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** data, bool is_middleware);
void PreUnmapMemory(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDeviceMemory memory, bool is_middleware);
VkResult MapMemory2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkMemoryMapInfoKHR* info, void** data, bool is_middleware);
void PreUnmapMemory2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkMemoryUnmapInfoKHR* info, bool is_middleware);
void PreFlushMappedMemoryRanges(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges);
void PreInvalidateMappedMemoryRanges(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges);
VkDeviceAddress GetBufferDeviceAddress(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkBufferDeviceAddressInfo* info);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
