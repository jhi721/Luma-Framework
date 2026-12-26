#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanImageHooks.cpp: images, their views, samplers, render passes and framebuffers

namespace Luma {
namespace Handlers {
namespace Vulkan {
bool PreDestroyRenderPass(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkRenderPass render_pass, const VkAllocationCallbacks* allocator);
VkResult CreateImage(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator, VkImage* image);
void GetDeviceImageMemoryRequirements(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* requirements);
void DestroyImage(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkImage image, const VkAllocationCallbacks* allocator);
VkResult CreateImageView(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view);
void PreDestroyImageView(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkImageView view, const VkAllocationCallbacks* allocator);
void PostCreateRenderPass(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* allocator, VkRenderPass* render_pass);
void PostCreateRenderPass2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* allocator, VkRenderPass* render_pass);
VkResult CreateFramebuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer);
void PreDestroyFramebuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* allocator);
VkResult CreateSampler(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkSamplerCreateInfo* info, const VkAllocationCallbacks* allocator, VkSampler* sampler);
void PreDestroySampler(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkSampler sampler, const VkAllocationCallbacks* allocator);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
