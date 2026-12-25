#pragma once

#include <cstdint>
#include <initializer_list>
#include <optional>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

namespace Luma {
namespace Utils {
namespace Vulkan {
// The first type with one of the `wanted` sets of properties, the preferred one first, of those `allowed` by the memory requirements
inline std::optional<uint32_t> FindMemoryType(const VkPhysicalDeviceMemoryProperties& properties, uint32_t allowed, std::initializer_list<VkMemoryPropertyFlags> wanted)
{
   for (const VkMemoryPropertyFlags flags : wanted)
   {
      for (uint32_t i = 0; i < properties.memoryTypeCount; i++)
      {
         if ((allowed & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
      }
   }
   return std::nullopt;
}

// Memory of the first of those types that has room for `size`: a small heap can be full. VK_ERROR_FEATURE_NOT_PRESENT if there is no such type.
template <typename Allocate>
VkResult AllocateMemory(const VkPhysicalDeviceMemoryProperties& properties, VkDeviceSize size, uint32_t allowed, std::initializer_list<VkMemoryPropertyFlags> wanted,
   Allocate&& allocate)
{
   VkResult result = VK_ERROR_FEATURE_NOT_PRESENT;
   while (const std::optional<uint32_t> type = FindMemoryType(properties, allowed, wanted))
   {
      allowed &= ~(1u << *type);
      // More than the whole heap can't even be asked for
      result = size <= properties.memoryHeaps[properties.memoryTypes[*type].heapIndex].size ? allocate(*type) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
      if (result != VK_ERROR_OUT_OF_DEVICE_MEMORY && result != VK_ERROR_OUT_OF_HOST_MEMORY)
         return result;
   }
   return result;
}
} // namespace Vulkan
} // namespace Utils
} // namespace Luma
