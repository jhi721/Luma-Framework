#include "Handlers/Vulkan/VulkanImageHandlers.hpp"

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"

namespace Luma {
namespace Handlers {
namespace Vulkan {
VkResult CreateSampler(const DeviceDispatch& dispatch, VkDevice device, const VkSamplerCreateInfo* info, const VkAllocationCallbacks* allocator, VkSampler* sampler)
{
   VkSamplerCreateInfo edited = *info;
   Notify(&GameEvents::on_create_sampler, device, edited);
   const VkResult result = dispatch.functions.CreateSampler(device, &edited, allocator, sampler);
   if (result == VK_SUCCESS && dispatch.objects)
      Vk::AddSampler(*dispatch.objects, *sampler, edited);
   return result;
}

void PreDestroySampler(const DeviceDispatch& dispatch, VkDevice, VkSampler sampler, const VkAllocationCallbacks*)
{
   if (dispatch.objects && sampler != VK_NULL_HANDLE)
      dispatch.objects->samplers.Remove(sampler);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
