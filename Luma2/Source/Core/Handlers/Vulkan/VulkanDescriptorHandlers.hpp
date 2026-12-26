#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanDescriptorHooks.cpp: descriptor sets, their pools and templates, and descriptors in memory

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PostAllocateDescriptorSets(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets);
void PreFreeDescriptorSets(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet* sets);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
