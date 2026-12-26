#include "Handlers/Vulkan/VulkanMemoryHandlers.hpp"

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Hooks/ThirdPartyModules.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanTransfers.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PostCreateBufferView(const DeviceDispatch& dispatch, VkDevice, const VkBufferViewCreateInfo* info, const VkAllocationCallbacks*, VkBufferView* view)
{
   if (dispatch.objects)
      Vk::AddBufferView(*dispatch.objects, *view, *info);
}

void PreDestroyBufferView(const DeviceDispatch& dispatch, VkDevice, VkBufferView view, const VkAllocationCallbacks*)
{
   if (dispatch.objects && view != VK_NULL_HANDLE)
      dispatch.objects->buffer_views.Remove(view);
}

void PreUnmapMemory(const DeviceDispatch& dispatch, VkDevice device, VkDeviceMemory memory, const void* caller)
{
   if (!Hooks::ThirdPartyModules::IsMiddleware(caller)) // Its mappings aren't the game's, as on D3D12
      Notify(&GameEvents::on_unmap, device, memory);
   if (!dispatch.objects)
      return;
#if DEVELOPMENT
   Trace::Vulkan::RecordUnmap(dispatch, "vkUnmapMemory", memory);
#endif
   Vk::UnmapMemory(*dispatch.objects, memory);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
