#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include <dxgiformat.h>

#include "Resources/Vulkan/VulkanImports.hpp"

// For the providers that generate in D3D12: the frame and its inputs, copied into textures of D3D12's
namespace Luma::Effects::FG::Vulkan {
// The device's extensions no provider can have whose swapchain isn't the driver's: the game gets a handle that nothing else can take, and can't wait
// for or time presents whose ids and fences aren't passed on
inline constexpr std::array<std::string_view, 13> OWN_SWAPCHAIN_REFUSED_EXTENSIONS = {VK_KHR_PRESENT_ID_EXTENSION_NAME, "VK_KHR_present_id2",
   VK_KHR_PRESENT_WAIT_EXTENSION_NAME, "VK_KHR_present_wait2", VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME, "VK_KHR_swapchain_maintenance1",
   VK_KHR_SHARED_PRESENTABLE_IMAGE_EXTENSION_NAME, VK_EXT_DISPLAY_CONTROL_EXTENSION_NAME, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME, "VK_EXT_present_timing",
   VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME, VK_AMD_DISPLAY_NATIVE_HDR_EXTENSION_NAME, VK_NV_LOW_LATENCY_2_EXTENSION_NAME};

// The shared texture's of an image. Never sRGB: D3D12 can't write that, and a copy keeps the bits. UNKNOWN for a depth stencil format, and one DXGI
// doesn't have.
DXGI_FORMAT GetSharedFormat(VkFormat format);
Resources::Imports::Vulkan::ImageDesc GetSharedImageDesc(DXGI_FORMAT format, VkExtent2D extent);

struct SharedCopy
{
   VkImage source = VK_NULL_HANDLE;
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; // The source's, before and after
   VkImage target = VK_NULL_HANDLE; // Imported
   VkExtent2D extent = {};
};

// Whole images, from the game's queue `family` to the other device. What the targets had is lost.
void CopyToShared(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, uint32_t family, std::span<const SharedCopy> copies);
} // namespace Luma::Effects::FG::Vulkan
