#pragma once

#include <cstddef>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanDescriptorHooks.cpp: descriptor sets, their pools and templates, and descriptors in memory

namespace Luma {
namespace Handlers {
namespace Vulkan {
VkResult WriteResourceDescriptorsEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkResourceDescriptorInfoEXT* resources, const VkHostAddressRangeEXT* descriptors);
void PostCreateDescriptorUpdateTemplate(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkDescriptorUpdateTemplateCreateInfo* info, const VkAllocationCallbacks* allocator, VkDescriptorUpdateTemplate* update_template);
void PreDestroyDescriptorUpdateTemplate(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDescriptorUpdateTemplate update_template, const VkAllocationCallbacks* allocator);
void PreDestroyDescriptorPool(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks* allocator);
void PostAllocateDescriptorSets(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets);
void PreFreeDescriptorSets(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet* sets);
void PreResetDescriptorPool(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags);
void UpdateDescriptorSets(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, uint32_t write_count, const VkWriteDescriptorSet* writes, uint32_t copy_count, const VkCopyDescriptorSet* copies);
void UpdateDescriptorSetWithTemplate(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate update_template, const void* data);
void GetDescriptorEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkDescriptorGetInfoEXT* info, size_t size, void* descriptor);
VkResult WriteSamplerDescriptorsEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkSamplerCreateInfo* samplers, const VkHostAddressRangeEXT* descriptors);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
