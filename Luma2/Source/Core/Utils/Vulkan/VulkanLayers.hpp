#pragma once

#include <Windows.h>

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <vector>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

namespace Luma {
namespace Utils {
namespace Vulkan {
// Whether the loader finds the layer. `next_gipa` is its vkGetInstanceProcAddr.
inline bool HasLayer(PFN_vkGetInstanceProcAddr next_gipa, std::string_view name)
{
   const auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(next_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"));
   uint32_t count = 0;
   if (!enumerate || enumerate(&count, nullptr) != VK_SUCCESS)
      return false;
   std::vector<VkLayerProperties> found(count);
   enumerate(&count, found.data());
   found.resize(count);
   return std::ranges::any_of(found, [name](const VkLayerProperties& layer) { return name == layer.layerName; });
}

// Khronos' validation layer, whoever turned it on: the loader keeps it loaded while an instance has it
inline bool IsValidationLayerLoaded()
{
   return GetModuleHandleW(L"VkLayer_khronos_validation.dll") != nullptr;
}
} // namespace Vulkan
} // namespace Utils
} // namespace Luma
