#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanShaderHooks.cpp: shader modules and objects, pipelines and their layouts

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PostCreatePipelineLayout(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkPipelineLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkPipelineLayout* layout);
bool PreDestroyPipelineLayout(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks* allocator);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
