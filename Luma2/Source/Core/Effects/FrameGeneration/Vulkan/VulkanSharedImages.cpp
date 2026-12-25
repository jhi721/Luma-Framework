#include "Effects/FrameGeneration/Vulkan/VulkanSharedImages.hpp"

#include <utility>
#include <vector>

#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma::Effects::FG::Vulkan {
namespace Imports = Resources::Imports::Vulkan;

DXGI_FORMAT GetSharedFormat(VkFormat format)
{
   if (Utils::Format::Vulkan::GetAspects(format) != VK_IMAGE_ASPECT_COLOR_BIT)
      return DXGI_FORMAT_UNKNOWN;
   const DXGI_FORMAT shared = Utils::Format::Vulkan::ToDXGI(format);
   switch (shared)
   {
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
   default: return shared;
   }
}

Imports::ImageDesc GetSharedImageDesc(DXGI_FORMAT format, VkExtent2D extent)
{
   return {.type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT,
      .format = Utils::Format::Vulkan::FromDXGI(format),
      .extent = extent,
      .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
}

void CopyToShared(const Hooks::Vulkan::DeviceFunctions& functions, VkCommandBuffer commands, uint32_t family, std::span<const SharedCopy> copies)
{
   std::vector<VkImage> targets;
   std::vector<VkImageMemoryBarrier> barriers;
   for (const SharedCopy& copy : copies)
   {
      targets.push_back(copy.target);
      barriers.push_back({.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
         .oldLayout = copy.layout,
         .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = copy.source,
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}});
   }
   Imports::BeginImages(functions, commands, targets);
   functions.CmdPipelineBarrier(
      commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
   for (const SharedCopy& copy : copies)
   {
      constexpr VkImageSubresourceLayers LAYERS = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      const VkImageCopy region = {.srcSubresource = LAYERS, .dstSubresource = LAYERS, .extent = {copy.extent.width, copy.extent.height, 1}};
      functions.CmdCopyImage(commands, copy.source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy.target, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
   }
   for (VkImageMemoryBarrier& barrier : barriers)
   {
      std::swap(barrier.oldLayout, barrier.newLayout);
      barrier.srcAccessMask = 0;
      barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
   }
   functions.CmdPipelineBarrier(
      commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
   Imports::GiveImages(functions, commands, family, targets);
}
} // namespace Luma::Effects::FG::Vulkan
