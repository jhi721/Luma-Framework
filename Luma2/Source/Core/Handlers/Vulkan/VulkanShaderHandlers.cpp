#include "Handlers/Vulkan/VulkanShaderHandlers.hpp"

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PostCreatePipelineLayout(const DeviceDispatch& dispatch, VkDevice, const VkPipelineLayoutCreateInfo* info, const VkAllocationCallbacks*, VkPipelineLayout* layout)
{
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::RecordPipelineLayout(*info);
#endif
      Vk::AddPipelineLayout(*dispatch.objects, *layout, *info);
   }
   Variants::OnCreatePipelineLayout(dispatch, *layout, *info);
}

bool PreDestroyPipelineLayout(const DeviceDispatch& dispatch, VkDevice, VkPipelineLayout layout, const VkAllocationCallbacks* allocator)
{
   if (dispatch.objects && layout != VK_NULL_HANDLE)
      dispatch.objects->pipeline_layouts.Remove(layout);
   return Variants::KeepPipelineLayout(dispatch, layout, allocator);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
