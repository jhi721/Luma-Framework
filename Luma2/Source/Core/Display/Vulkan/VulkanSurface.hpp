#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include <Windows.h>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

// What Luma changes in the answers of a surface and in a request for its swapchain. Without state, so it's tested without a GPU (VulkanEventsTest).
namespace Luma {
namespace Display {
namespace Swapchain {
namespace Vulkan {
constexpr bool IsHdrColorSpace(VkColorSpaceKHR color_space)
{
   switch (color_space)
   {
   case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT: // scRGB
   case VK_COLOR_SPACE_EXTENDED_SRGB_NONLINEAR_EXT:
   case VK_COLOR_SPACE_BT2020_LINEAR_EXT:
   case VK_COLOR_SPACE_HDR10_ST2084_EXT:
   case VK_COLOR_SPACE_HDR10_HLG_EXT:
   case VK_COLOR_SPACE_DOLBYVISION_EXT:
      return true;
   default:
      return false;
   }
}

constexpr VkSurfaceFormatKHR& GetSurfaceFormat(VkSurfaceFormatKHR& format)
{
   return format;
}

constexpr VkSurfaceFormatKHR& GetSurfaceFormat(VkSurfaceFormat2KHR& format)
{
   return format.surfaceFormat;
}

// Answers the game's query of a surface's formats without those of HDR color spaces. `query` is the driver's, with the last two parameters. A surface
// that only has HDR ones keeps them. What the game chains to a VkSurfaceFormat2KHR isn't filled.
template <typename Format>
VkResult GetSdrFormats(const auto& query, uint32_t* count, Format* formats)
{
   uint32_t found_count = 0;
   if (const VkResult result = query(&found_count, static_cast<Format*>(nullptr)); result != VK_SUCCESS)
      return result;
   Format empty = {};
   if constexpr (requires { empty.sType; })
      empty.sType = VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR;
   std::vector<Format> found(found_count, empty);
   if (const VkResult result = query(&found_count, found.data()); result < VK_SUCCESS)
      return result;
   found.resize(found_count);
   const auto is_hdr = [](Format& format) { return IsHdrColorSpace(GetSurfaceFormat(format).colorSpace); };
   if (!std::ranges::all_of(found, is_hdr))
      std::erase_if(found, is_hdr);
   const uint32_t all = uint32_t(found.size());
   if (!formats)
   {
      *count = all;
      return VK_SUCCESS;
   }
   *count = std::min(*count, all);
   for (uint32_t i = 0; i < *count; i++)
      GetSurfaceFormat(formats[i]) = GetSurfaceFormat(found[i]);
   return *count < all ? VK_INCOMPLETE : VK_SUCCESS;
}

constexpr bool IsTearing(VkPresentModeKHR mode)
{
   return mode == VK_PRESENT_MODE_IMMEDIATE_KHR || mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
}

// The game's mode with tearing or without it, the game's own when the surface has none for that. FIFO is always there.
constexpr VkPresentModeKHR FindPresentMode(VkPresentModeKHR game, bool tearing, std::span<const VkPresentModeKHR> supported)
{
   if (tearing == IsTearing(game))
      return game;
   const VkPresentModeKHR wanted = tearing ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_MAILBOX_KHR;
   // Relaxed FIFO waits for the display as FIFO does, immediate doesn't as mailbox
   if (game != VK_PRESENT_MODE_FIFO_RELAXED_KHR && std::ranges::contains(supported, wanted))
      return wanted;
   return tearing ? game : VK_PRESENT_MODE_FIFO_KHR;
}

// The real swapchain's size for the game's (Development.Swapchain.Scale), within what the surface scales from
constexpr VkExtent2D ScaleExtent(VkExtent2D game, float scale, VkExtent2D smallest, VkExtent2D largest)
{
   const auto apply = [scale](uint32_t size, uint32_t least, uint32_t most) {
      least = (least == UINT32_MAX ? 1u : std::max(least, 1u)); // The largest number: the surface has no limit of its own
      return std::clamp(uint32_t(float(size) * scale + 0.5f), least, std::max(most, least));
   };
   return {apply(game.width, smallest.width, largest.width), apply(game.height, smallest.height, largest.height)};
}

// ChangeDisplaySettings: a mode for as long as the game runs, other than the current one. Not a test, nor one that is kept in the registry.
template <typename Mode>
bool IsFullscreenMode(const Mode& asked, const Mode& current, DWORD flags)
{
   if ((flags & ~DWORD(CDS_FULLSCREEN)) != 0)
      return false;
   const auto differs = [&](DWORD field, DWORD Mode::* value) { return (asked.dmFields & field) && asked.*value != current.*value; };
   // 0 and 1 are the display's default rate
   return differs(DM_PELSWIDTH, &Mode::dmPelsWidth) || differs(DM_PELSHEIGHT, &Mode::dmPelsHeight) || differs(DM_BITSPERPEL, &Mode::dmBitsPerPel) ||
      (asked.dmDisplayFrequency > 1 && differs(DM_DISPLAYFREQUENCY, &Mode::dmDisplayFrequency));
}
} // namespace Vulkan
} // namespace Swapchain
} // namespace Display
} // namespace Luma
