#pragma once

#include <cstdint>
#include <optional>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include "System/DXGI/DXGIMemory.hpp"

namespace Luma {
namespace System {
namespace Vulkan {
// The LUID of the DXGI adapter it is, as DXGI::QueryVideoMemory takes it. On an instance older than Vulkan 1.1 without the
// extension it's the first adapter with its PCI ids. None if there is no such adapter.
std::optional<uint64_t> FindAdapterLuid(VkPhysicalDevice physical_device);
// The video memory of the device's adapter. Any thread outside the loader lock.
std::optional<DXGI::VideoMemoryInfo> QueryVideoMemory(VkDevice device);
} // namespace Vulkan
} // namespace System
} // namespace Luma
