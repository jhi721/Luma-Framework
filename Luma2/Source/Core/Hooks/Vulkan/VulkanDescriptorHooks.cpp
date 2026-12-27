#include "Handlers/Vulkan/VulkanDescriptorHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
VkResult VKAPI_CALL DetourWriteResourceDescriptorsEXT(VkDevice device, uint32_t count, const VkResourceDescriptorInfoEXT* resources, const VkHostAddressRangeEXT* descriptors)
{
   return PassToHandler<&DeviceFunctions::WriteResourceDescriptorsEXT, &Handlers::Vulkan::WriteResourceDescriptorsEXT>(device, count, resources, descriptors);
}

VkResult VKAPI_CALL DetourCreateDescriptorUpdateTemplate(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo* info, const VkAllocationCallbacks* allocator, VkDescriptorUpdateTemplate* update_template)
{
   return HandleAfter<&DeviceFunctions::CreateDescriptorUpdateTemplate, &Handlers::Vulkan::PostCreateDescriptorUpdateTemplate>(device, info, allocator, update_template);
}

void VKAPI_CALL DetourDestroyDescriptorUpdateTemplate(VkDevice device, VkDescriptorUpdateTemplate update_template, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyDescriptorUpdateTemplate, &Handlers::Vulkan::PreDestroyDescriptorUpdateTemplate>(device, update_template, allocator);
}

void VKAPI_CALL DetourDestroyDescriptorPool(VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyDescriptorPool, &Handlers::Vulkan::PreDestroyDescriptorPool>(device, pool, allocator);
}

VkResult VKAPI_CALL DetourAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets)
{
   return HandleAfter<&DeviceFunctions::AllocateDescriptorSets, &Handlers::Vulkan::PostAllocateDescriptorSets>(device, info, sets);
}

VkResult VKAPI_CALL DetourFreeDescriptorSets(VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet* sets)
{
   return HandleBefore<&DeviceFunctions::FreeDescriptorSets, &Handlers::Vulkan::PreFreeDescriptorSets>(device, pool, count, sets);
}

VkResult VKAPI_CALL DetourResetDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags)
{
   return HandleBefore<&DeviceFunctions::ResetDescriptorPool, &Handlers::Vulkan::PreResetDescriptorPool>(device, pool, flags);
}

void VKAPI_CALL DetourUpdateDescriptorSets(VkDevice device, uint32_t write_count, const VkWriteDescriptorSet* writes, uint32_t copy_count, const VkCopyDescriptorSet* copies)
{
   PassToHandler<&DeviceFunctions::UpdateDescriptorSets, &Handlers::Vulkan::UpdateDescriptorSets>(device, write_count, writes, copy_count, copies);
}

void VKAPI_CALL DetourUpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate update_template, const void* data)
{
   PassToHandler<&DeviceFunctions::UpdateDescriptorSetWithTemplate, &Handlers::Vulkan::UpdateDescriptorSetWithTemplate>(device, set, update_template, data);
}

void VKAPI_CALL DetourGetDescriptorEXT(VkDevice device, const VkDescriptorGetInfoEXT* info, size_t size, void* descriptor)
{
   PassToHandler<&DeviceFunctions::GetDescriptorEXT, &Handlers::Vulkan::GetDescriptorEXT>(device, info, size, descriptor);
}

VkResult VKAPI_CALL DetourWriteSamplerDescriptorsEXT(VkDevice device, uint32_t count, const VkSamplerCreateInfo* samplers, const VkHostAddressRangeEXT* descriptors)
{
   return PassToHandler<&DeviceFunctions::WriteSamplerDescriptorsEXT, &Handlers::Vulkan::WriteSamplerDescriptorsEXT>(device, count, samplers, descriptors);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
