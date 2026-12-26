#include "Handlers/Vulkan/VulkanImageHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
void VKAPI_CALL DetourDestroyRenderPass(VkDevice device, VkRenderPass render_pass, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyRenderPass, &Handlers::Vulkan::PreDestroyRenderPass>(device, render_pass, allocator);
}

VkResult VKAPI_CALL DetourCreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator, VkImage* image)
{
   return PassToHandler<&DeviceFunctions::CreateImage, &Handlers::Vulkan::CreateImage>(device, info, allocator, image);
}

void VKAPI_CALL DetourGetDeviceImageMemoryRequirements(VkDevice device, const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   PassToHandler<&DeviceFunctions::GetDeviceImageMemoryRequirements, &Handlers::Vulkan::GetDeviceImageMemoryRequirements>(device, info, requirements);
}

void VKAPI_CALL DetourDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* allocator)
{
   PassToHandler<&DeviceFunctions::DestroyImage, &Handlers::Vulkan::DestroyImage>(device, image, allocator);
}

VkResult VKAPI_CALL DetourCreateImageView(VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view)
{
   return PassToHandler<&DeviceFunctions::CreateImageView, &Handlers::Vulkan::CreateImageView>(device, info, allocator, view);
}

void VKAPI_CALL DetourDestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyImageView, &Handlers::Vulkan::PreDestroyImageView>(device, view, allocator);
}

VkResult VKAPI_CALL DetourCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* allocator, VkRenderPass* render_pass)
{
   return HandleAfter<&DeviceFunctions::CreateRenderPass, &Handlers::Vulkan::PostCreateRenderPass>(device, info, allocator, render_pass);
}

VkResult VKAPI_CALL DetourCreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* allocator, VkRenderPass* render_pass)
{
   return HandleAfter<&DeviceFunctions::CreateRenderPass2, &Handlers::Vulkan::PostCreateRenderPass2>(device, info, allocator, render_pass);
}

VkResult VKAPI_CALL DetourCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer)
{
   return PassToHandler<&DeviceFunctions::CreateFramebuffer, &Handlers::Vulkan::CreateFramebuffer>(device, info, allocator, framebuffer);
}

void VKAPI_CALL DetourDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyFramebuffer, &Handlers::Vulkan::PreDestroyFramebuffer>(device, framebuffer, allocator);
}

void VKAPI_CALL DetourDestroySampler(VkDevice device, VkSampler sampler, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroySampler, &Handlers::Vulkan::PreDestroySampler>(device, sampler, allocator);
}

VkResult VKAPI_CALL DetourCreateSampler(VkDevice device, const VkSamplerCreateInfo* info, const VkAllocationCallbacks* allocator, VkSampler* sampler)
{
   return PassToHandler<&DeviceFunctions::CreateSampler, &Handlers::Vulkan::CreateSampler>(device, info, allocator, sampler);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
