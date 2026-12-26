#include "Handlers/Vulkan/VulkanDescriptorHandlers.hpp"

#include <cstddef>
#include <span>
#include <vector>

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace Upgrades = Resources::Upgrade::Vulkan;
using SamplerPatch = Resources::Samplers::Vulkan::Patch;

VkResult WriteResourceDescriptorsEXT(const DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkResourceDescriptorInfoEXT* resources, const VkHostAddressRangeEXT* descriptors)
{
   Live::OnDescriptorInMemory(dispatch);
   const Upgrades::DescriptorRequest request(dispatch, {resources, count});
   const VkResult result = dispatch.functions.WriteResourceDescriptorsEXT(device, count, request.Get(), descriptors);
   for (uint32_t i = 0; result == VK_SUCCESS && dispatch.objects && i < count; i++)
      Vk::AddDescriptor(dispatch, request.Get()[i], descriptors[i]);
   return result;
}

void PostCreateDescriptorUpdateTemplate(const DeviceDispatch& dispatch, VkDevice, const VkDescriptorUpdateTemplateCreateInfo* info, const VkAllocationCallbacks*, VkDescriptorUpdateTemplate* update_template)
{
   if (dispatch.objects)
      Vk::AddUpdateTemplate(*dispatch.objects, *update_template, *info);
}

void PreDestroyDescriptorUpdateTemplate(const DeviceDispatch& dispatch, VkDevice, VkDescriptorUpdateTemplate update_template, const VkAllocationCallbacks*)
{
   if (dispatch.objects && update_template != VK_NULL_HANDLE)
      dispatch.objects->update_templates.Remove(update_template);
}

void PreDestroyDescriptorPool(const DeviceDispatch& dispatch, VkDevice, VkDescriptorPool pool, const VkAllocationCallbacks*)
{
   if (dispatch.objects && pool != VK_NULL_HANDLE)
      Vk::RemoveDescriptorPool(*dispatch.objects, pool);
}

void PostAllocateDescriptorSets(const DeviceDispatch& dispatch, VkDevice, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets)
{
   if (dispatch.objects)
      Vk::AddSets(*dispatch.objects, *info, sets);
}

void PreFreeDescriptorSets(const DeviceDispatch& dispatch, VkDevice, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet* sets)
{
   if (dispatch.objects)
      Vk::RemoveSets(*dispatch.objects, pool, {sets, count});
}

void PreResetDescriptorPool(const DeviceDispatch& dispatch, VkDevice, VkDescriptorPool pool, VkDescriptorPoolResetFlags)
{
   if (dispatch.objects)
      Vk::ResetDescriptorPool(*dispatch.objects, pool);
}

void UpdateDescriptorSets(const DeviceDispatch& dispatch, VkDevice device, uint32_t write_count, const VkWriteDescriptorSet* writes, uint32_t copy_count, const VkCopyDescriptorSet* copies)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, VK_NULL_HANDLE);
   live.Writes(write_count, writes);
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   const VkWriteDescriptorSet* const patched = patch.GetWrites({writes, write_count}).data(); // Before UpdateSets: it sets the selection's `is_exact`
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::SetWrites, write_count + copy_count);
#endif
      Vk::UpdateSets(*dispatch.objects, {writes, write_count}, {copies, copy_count}, patch.GetSelection());
   }
   dispatch.functions.UpdateDescriptorSets(device, write_count, patched, copy_count, copies);
}

void UpdateDescriptorSetWithTemplate(const DeviceDispatch& dispatch, VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate update_template, const void* data)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, VK_NULL_HANDLE);
   live.TemplateData(update_template, data);
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   if (const Vk::UpdateTemplate* const found = dispatch.objects ? dispatch.objects->update_templates.Get(update_template) : nullptr)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::SetWrites, found->count);
#endif
      const void* const patched = patch.GetTemplateData(*found, data);
      Vk::UpdateSet(*dispatch.objects, set, *found, data, patch.GetSelection());
      data = patched;
   }
   dispatch.functions.UpdateDescriptorSetWithTemplate(device, set, update_template, data);
}

void GetDescriptorEXT(const DeviceDispatch& dispatch, VkDevice device, const VkDescriptorGetInfoEXT* info, size_t size, void* descriptor)
{
   if (info->type != VK_DESCRIPTOR_TYPE_SAMPLER)
      Live::OnDescriptorInMemory(dispatch);
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   dispatch.functions.GetDescriptorEXT(device, patch.GetDescriptor(*info), size, descriptor);
   if (dispatch.objects)
      Vk::AddDescriptor(*dispatch.objects, *info, {static_cast<const std::byte*>(descriptor), size});
}

VkResult WriteSamplerDescriptorsEXT(const DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkSamplerCreateInfo* samplers, const VkHostAddressRangeEXT* descriptors)
{
   std::vector<VkSamplerCreateInfo> edited;
   if (CommandEvent<&DeviceFunctions::WriteSamplerDescriptorsEXT>::IsNeeded())
   {
      edited.assign(samplers, samplers + count);
      for (VkSamplerCreateInfo& sampler : edited)
         Notify(&GameEvents::on_create_sampler, device, sampler);
      samplers = edited.data();
   }
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   samplers = patch.GetSamplers({samplers, count});
   const VkResult result = dispatch.functions.WriteSamplerDescriptorsEXT(device, count, samplers, descriptors);
   for (uint32_t i = 0; result == VK_SUCCESS && dispatch.objects && i < count; i++)
      Vk::AddDescriptor(dispatch, samplers[i], descriptors[i]);
   return result;
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
