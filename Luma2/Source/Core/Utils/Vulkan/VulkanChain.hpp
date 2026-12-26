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
} // namespace Vulkan
} // namespace Utils
} // namespace Luma
