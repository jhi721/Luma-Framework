#include "Resources/Vulkan/VulkanSetCopies.hpp"

#include <deque>
#include <utility>
#include <vector>

#include "Hooks/HookScope.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

namespace Luma {
namespace Resources {
namespace Vulkan {
namespace Vk = Tracking::Vulkan;

std::shared_ptr<Vk::DescriptorSet::Substitute> CopySet(const std::shared_ptr<Owner>& owner, const Hooks::Vulkan::DeviceDispatch& dispatch, VkDescriptorSet source,
   Vk::DescriptorSet& set, const SetEdit& edit, std::move_only_function<void()> on_destroy)
{
   const Vk::SetLayout& layout = *set.layout;
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   Hooks::Scope::Guard scope;
   const VkDescriptorPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = uint32_t(layout.pool_sizes.size()), .pPoolSizes = layout.pool_sizes.data()};
   VkDescriptorPool pool = VK_NULL_HANDLE;
   if (functions.CreateDescriptorPool(dispatch.device, &pool_info, nullptr, &pool) != VK_SUCCESS)
      return nullptr;
   auto copy = std::make_shared<Vk::DescriptorSet::Substitute>();
   const VkDescriptorSetAllocateInfo allocate = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &layout.copy};
   if (functions.AllocateDescriptorSets(dispatch.device, &allocate, &copy->handle) != VK_SUCCESS)
   {
      functions.DestroyDescriptorPool(dispatch.device, pool, nullptr);
      return nullptr;
   }
   copy->owned = std::make_shared<Owned>(owner, [pool, on_destroy = std::move(on_destroy)](const Owner& destroying) mutable {
      destroying.functions.DestroyDescriptorPool(destroying.device, pool, nullptr);
      if (on_destroy)
         on_destroy();
   });

   std::vector<VkCopyDescriptorSet> copies;
   std::vector<VkWriteDescriptorSet> writes;
   std::deque<SetWrite> edits; // `writes` point to them
   for (const auto& [slot, descriptors] : set.GetBindings(*dispatch.objects))
   {
      const auto binding = layout.bindings.find(slot);
      if (binding == layout.bindings.end() || (binding->second.type == VK_DESCRIPTOR_TYPE_SAMPLER && !binding->second.immutable_samplers.empty()))
         continue;
      for (uint32_t element = 0; element < descriptors.size(); element++)
      {
         const Vk::Descriptor& descriptor = descriptors[element];
         if (!descriptor.image && !descriptor.sampler && !descriptor.buffer && !descriptor.buffer_view)
            continue;
         // One whose view is gone: the draws can't read it, but for an edited one
         const bool gone = descriptor.is_gone || (descriptor.image && dispatch.objects->image_views.Find(descriptor.image->handle) != descriptor.image);
         const SetWrite& write = edits.emplace_back(edit(slot, element, binding->second.type, descriptor));
         if (write.skip || (gone && !write.buffer && (!write.image || write.image->imageView == (descriptor.image ? descriptor.image->handle : VkImageView(VK_NULL_HANDLE)))))
            continue;
         // The game's sampler is gone, and a null one isn't allowed
         if (write.image && write.image->sampler == VK_NULL_HANDLE && Vk::HasSampler(binding->second.type) && binding->second.immutable_samplers.empty())
            continue;
         if (write.image || write.buffer)
         {
            writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
               .dstSet = copy->handle,
               .dstBinding = slot,
               .dstArrayElement = element,
               .descriptorCount = 1,
               .descriptorType = binding->second.type,
               .pImageInfo = write.image ? &*write.image : nullptr,
               .pBufferInfo = write.buffer ? &*write.buffer : nullptr});
            continue;
         }
         copies.push_back({.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
            .srcSet = source,
            .srcBinding = slot,
            .srcArrayElement = element,
            .dstSet = copy->handle,
            .dstBinding = slot,
            .dstArrayElement = element,
            .descriptorCount = 1});
      }
   }
   functions.UpdateDescriptorSets(dispatch.device, uint32_t(writes.size()), writes.data(), uint32_t(copies.size()), copies.data());
   return copy;
}
} // namespace Vulkan
} // namespace Resources
} // namespace Luma
