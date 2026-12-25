#include "Compatibility/Vulkan/VulkanCompatibility.hpp"

#include <memory>
#include <vector>

#include "Resources/Vulkan/VulkanUpgrades.hpp"

namespace Luma {
namespace Compatibility {
namespace Vulkan {
VkFormat FindRealFormat(const void* command_buffer, VkImage image)
{
   if (!image)
      return VK_FORMAT_UNDEFINED;
   std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch;
   if (command_buffer)
      dispatch = Hooks::Vulkan::FindDevice(command_buffer);
   else if (const auto devices = Hooks::Vulkan::GetDevices(); devices.size() == 1)
      dispatch = devices.front();
   return dispatch ? Resources::Upgrade::Vulkan::GetRealFormat(*dispatch, image) : VK_FORMAT_UNDEFINED;
}
} // namespace Vulkan
} // namespace Compatibility
} // namespace Luma
