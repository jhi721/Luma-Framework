#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <dxgiformat.h>

#include "Resources/Vulkan/VulkanImports.hpp"

// For the providers that generate in D3D12: the game's images, which are Luma's, and the frame and its inputs, copied into textures of D3D12's
namespace Luma::Effects::FG::Vulkan {
// The game's, for the queues of the two families, which can be one. As many as it asks for, but at least two, as a driver gives: DOOM (2016) asks for 2 and
// ends with an error when it gets more. The error when they can't be made.
std::expected<std::vector<Resources::Imports::Vulkan::AllocatedImage>, std::string> CreateGameImages(
   const std::shared_ptr<Resources::Imports::Vulkan::Owner>& owner, const VkSwapchainCreateInfoKHR& info, std::array<uint32_t, 2> families);
// As vkGetSwapchainImagesKHR
VkResult ListImages(std::span<const Resources::Imports::Vulkan::AllocatedImage> images, uint32_t* count, VkImage* result);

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

// Whole images, from the game's queue `family` to the other device, which gets the imported `others` too, without a copy. What the targets and the others had
// is lost.
void CopyToShared(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, uint32_t family, std::span<const SharedCopy> copies,
   std::span<const VkImage> others = {});
} // namespace Luma::Effects::FG::Vulkan
