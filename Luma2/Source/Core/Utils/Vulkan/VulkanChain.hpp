#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

namespace Luma {
namespace Utils {
namespace Vulkan {
// Null for a chain (a pNext) without one
template <typename Info>
const Info* FindInChain(const void* chain, VkStructureType type)
{
   for (auto* info = static_cast<const VkBaseInStructure*>(chain); info; info = info->pNext)
   {
      if (info->sType == type)
         return reinterpret_cast<const Info*>(info);
   }
   return nullptr;
}

// In an image's chain, where it has no meaning and drivers skip it. Wolfenstein: Youngblood leaves it there for all its render targets.
constexpr bool IsSkippedForImages(VkStructureType type)
{
   return type == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
}
} // namespace Vulkan
} // namespace Utils
} // namespace Luma
