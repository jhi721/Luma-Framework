#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanImageHooks.cpp: images, their views, samplers, render passes and framebuffers

namespace Luma {
namespace Handlers {
namespace Vulkan {
VkResult CreateSampler(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkSamplerCreateInfo* info, const VkAllocationCallbacks* allocator, VkSampler* sampler);
void PreDestroySampler(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkSampler sampler, const VkAllocationCallbacks* allocator);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
