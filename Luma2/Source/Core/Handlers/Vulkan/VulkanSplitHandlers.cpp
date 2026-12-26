#include "Handlers/Vulkan/VulkanSplitHandlers.hpp"

#include <mutex>

namespace Luma {
namespace Handlers {
namespace Vulkan {
std::string FindUnknownCommand(const DeviceDispatch& dispatch, std::span<const std::string> names)
{
   Splits::DeviceState& state = *dispatch.splits;
   std::scoped_lock lock(state.mutex);
   for (; state.unknown.empty() && state.checked < names.size(); state.checked++)
   {
      if (dispatch.get_device_proc_addr(dispatch.device, names[state.checked].c_str()))
         state.unknown = names[state.checked];
   }
   return state.unknown;
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
