#pragma once

#include <dxgiformat.h>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

namespace Luma {
namespace Utils {
namespace Format {
namespace Vulkan {
// The dev tools name and decode formats by DXGI id. UNKNOWN for a format DXGI has no equal of.
DXGI_FORMAT ToDXGI(VkFormat format);
// UNDEFINED for a format Vulkan has no equal of, a typeless one included
VkFormat FromDXGI(DXGI_FORMAT format);
// Integers the shader reads as such, not normalized to floats
bool IsUint(VkFormat format);
bool IsSint(VkFormat format);
// Of the 8 bit ones a swapchain can have: shaders write and read linear values, encoded by the hardware
bool IsSrgb(VkFormat format);
// Every aspect of the format: what a layout transition of its image covers
VkImageAspectFlags GetAspects(VkFormat format);
// How the bytes of a depth or stencil aspect copied to a buffer read
DXGI_FORMAT GetAspectFormat(VkFormat format, VkImageAspectFlagBits aspect);
} // namespace Vulkan
} // namespace Format
} // namespace Utils
} // namespace Luma
