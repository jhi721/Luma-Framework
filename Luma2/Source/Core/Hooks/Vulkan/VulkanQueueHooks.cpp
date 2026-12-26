#include "Handlers/Vulkan/VulkanQueueHandlers.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
VkResult VKAPI_CALL DetourQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
   const DeviceDispatch* const dispatch = FindDeviceCached(queue);
   return dispatch ? Handlers::Vulkan::QueueSubmit(*dispatch, !Scope::IsActive(), queue, count, submits, fence) : VK_ERROR_DEVICE_LOST;
}

VkResult VKAPI_CALL DetourQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence)
{
   const DeviceDispatch* const dispatch = FindDeviceCached(queue);
   return dispatch ? Handlers::Vulkan::QueueSubmit2(*dispatch, !Scope::IsActive(), queue, count, submits, fence) : VK_ERROR_DEVICE_LOST;
}

// The queue's lock is for Luma's and the libraries' calls too
VkResult VKAPI_CALL DetourQueueBindSparse(VkQueue queue, uint32_t count, const VkBindSparseInfo* binds, VkFence fence)
{
   const DeviceDispatch* const dispatch = FindDeviceCached(queue);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   const QueueCall call(*dispatch, queue);
   return dispatch->functions.QueueBindSparse(queue, count, binds, fence);
}

VkResult VKAPI_CALL DetourQueueWaitIdle(VkQueue queue)
{
   const DeviceDispatch* const dispatch = FindDeviceCached(queue);
   return dispatch ? WaitIdle(*dispatch, queue) : VK_ERROR_DEVICE_LOST;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
