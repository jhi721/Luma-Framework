#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Compatibility {
namespace Vulkan {
// An upgraded image on Vulkan is the game's own, there is no mirror to pass instead: only the format the game names is wrong. It has to be
// right for the library's views even while Luma is off.
// UNDEFINED for an image that isn't upgraded. `command_buffer` tells the device, null when the game doesn't name one: the only device, if there's one.
VkFormat FindRealFormat(const void* command_buffer, VkImage image);

// True when the format was wrong
template <typename Format>
bool CorrectFormat(const void* command_buffer, VkImage image, Format& format)
{
   const VkFormat real = FindRealFormat(command_buffer, image);
   if (real == VK_FORMAT_UNDEFINED || format == Format(real))
      return false;
   format = Format(real);
   return true;
}

// VkImage in the void* of FidelityFX and Streamline
inline VkImage ToImage(void* image)
{
   return VkImage(uintptr_t(image));
}
} // namespace Vulkan
} // namespace Compatibility
} // namespace Luma
