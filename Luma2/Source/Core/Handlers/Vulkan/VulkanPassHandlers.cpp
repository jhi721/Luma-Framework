#include "Handlers/Vulkan/VulkanPassHandlers.hpp"

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PreCmdNextSubpass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSubpassContents contents)
{
   if (dispatch.objects)
      Vk::OnNextSubpass(dispatch, command_buffer, contents);
}

void PreCmdNextSubpass2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSubpassBeginInfo* begin, const VkSubpassEndInfo*)
{
   PreCmdNextSubpass(dispatch, command_buffer, begin->contents);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
