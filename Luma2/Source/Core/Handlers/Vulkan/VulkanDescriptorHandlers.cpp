#include "Handlers/Vulkan/VulkanDescriptorHandlers.hpp"

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"

namespace Luma {
namespace Handlers {
namespace Vulkan {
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
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
