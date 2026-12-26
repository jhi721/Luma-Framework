#include <cstddef>
#include <span>
#include <vector>

#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
VkResult VKAPI_CALL DetourWriteResourceDescriptorsEXT(VkDevice device, uint32_t count, const VkResourceDescriptorInfoEXT* resources, const VkHostAddressRangeEXT* descriptors)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.WriteResourceDescriptorsEXT(device, count, resources, descriptors);
   Live::OnDescriptorInMemory(*context.dispatch);
   const Upgrades::DescriptorRequest request(*context.dispatch, {resources, count});
   const VkResult result = context->functions.WriteResourceDescriptorsEXT(device, count, request.Get(), descriptors);
   for (uint32_t i = 0; result == VK_SUCCESS && context.followed && i < count; i++)
      Vk::AddDescriptor(*context.dispatch, request.Get()[i], descriptors[i]);
   return result;
}

LUMA_CREATE_DETOUR(CreateDescriptorUpdateTemplate, VkDescriptorUpdateTemplateCreateInfo, VkDescriptorUpdateTemplate, AddUpdateTemplate)
LUMA_DESTROY_DETOUR(DestroyDescriptorUpdateTemplate, VkDescriptorUpdateTemplate, context->objects->update_templates.Remove(handle))
LUMA_DESTROY_DETOUR(DestroyDescriptorPool, VkDescriptorPool, Vk::RemoveDescriptorPool(*context->objects, handle))

VkResult VKAPI_CALL DetourAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.AllocateDescriptorSets(device, info, sets);
   if (result == VK_SUCCESS && context.followed)
      Vk::AddSets(*context->objects, *info, sets);
   return result;
}

VkResult VKAPI_CALL DetourFreeDescriptorSets(VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet* sets)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (context.followed)
      Vk::RemoveSets(*context->objects, pool, {sets, count});
   return context->functions.FreeDescriptorSets(device, pool, count, sets);
}

VkResult VKAPI_CALL DetourResetDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (context.followed)
      Vk::ResetDescriptorPool(*context->objects, pool);
   return context->functions.ResetDescriptorPool(device, pool, flags);
}

void VKAPI_CALL DetourUpdateDescriptorSets(VkDevice device, uint32_t write_count, const VkWriteDescriptorSet* writes, uint32_t copy_count, const VkCopyDescriptorSet* copies)
{
   LUMA_CONTEXT(device)
   Live::Call live(context.dispatch, context.followed, VK_NULL_HANDLE);
   live.Writes(write_count, writes);
   SamplerPatch patch(context.dispatch, context.followed);
   const VkWriteDescriptorSet* const patched = patch.GetWrites({writes, write_count}).data(); // Before UpdateSets: it sets the selection's `is_exact`
   LUMA_FOLLOW(LUMA_COUNT(SetWrites, write_count + copy_count) Vk::UpdateSets(*context->objects, {writes, write_count}, {copies, copy_count}, patch.GetSelection()))
   context->functions.UpdateDescriptorSets(device, write_count, patched, copy_count, copies);
}

void VKAPI_CALL DetourUpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate update_template, const void* data)
{
   LUMA_CONTEXT(device)
   Live::Call live(context.dispatch, context.followed, VK_NULL_HANDLE);
   live.TemplateData(update_template, data);
   SamplerPatch patch(context.dispatch, context.followed);
   if (const Vk::UpdateTemplate* const found = context.followed ? context->objects->update_templates.Get(update_template) : nullptr)
   {
      LUMA_COUNT(SetWrites, found->count)
      const void* const patched = patch.GetTemplateData(*found, data);
      Vk::UpdateSet(*context->objects, set, *found, data, patch.GetSelection());
      data = patched;
   }
   context->functions.UpdateDescriptorSetWithTemplate(device, set, update_template, data);
}

void VKAPI_CALL DetourGetDescriptorEXT(VkDevice device, const VkDescriptorGetInfoEXT* info, size_t size, void* descriptor)
{
   LUMA_CONTEXT(device)
   if (context.from_game && info->type != VK_DESCRIPTOR_TYPE_SAMPLER)
      Live::OnDescriptorInMemory(*context.dispatch);
   SamplerPatch patch(context.dispatch, context.followed);
   context->functions.GetDescriptorEXT(device, patch.GetDescriptor(*info), size, descriptor);
   if (context.followed)
      Vk::AddDescriptor(*context->objects, *info, {static_cast<const std::byte*>(descriptor), size});
}

VkResult VKAPI_CALL DetourWriteSamplerDescriptorsEXT(VkDevice device, uint32_t count, const VkSamplerCreateInfo* samplers, const VkHostAddressRangeEXT* descriptors)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   std::vector<VkSamplerCreateInfo> edited;
   if (context.from_game && CommandEvent<&DeviceFunctions::WriteSamplerDescriptorsEXT>::IsNeeded())
   {
      edited.assign(samplers, samplers + count);
      for (VkSamplerCreateInfo& sampler : edited)
         Notify(&GameEvents::on_create_sampler, device, sampler);
      samplers = edited.data();
   }
   SamplerPatch patch(context.dispatch, context.followed);
   samplers = patch.GetSamplers({samplers, count});
   const VkResult result = context->functions.WriteSamplerDescriptorsEXT(device, count, samplers, descriptors);
   for (uint32_t i = 0; result == VK_SUCCESS && context.followed && i < count; i++)
      Vk::AddDescriptor(*context.dispatch, samplers[i], descriptors[i]);
   return result;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
