#if DEVELOPMENT
#include "Trace/Vulkan/VulkanImageCopies.hpp"

#include <algorithm>
#include <format>
#include <vector>

#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace Vulkan {
using Tracking::Vulkan::CommandBuffer;
using Tracking::Vulkan::Image;
using Tracking::Vulkan::MoveImage;

std::optional<Resources::Allocator::Vulkan::AllocatedImage> CreateImage(const DeviceDispatch& dispatch, const VkImageCreateInfo& info)
{
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   VkImageFormatProperties limits = {};
   // Creating one the device doesn't support isn't an error it has to report
   if (!instance ||
      instance->get_physical_device_image_format_properties(dispatch.physical_device, info.format, info.imageType, info.tiling, info.usage, info.flags, &limits) !=
         VK_SUCCESS ||
      !(limits.sampleCounts & info.samples))
      return std::nullopt;
   std::vector<uint32_t> families = dispatch.creation.queue_families;
   std::ranges::sort(families);
   families.erase(std::ranges::unique(families).begin(), families.end());
   VkImageCreateInfo shared = info;
   if (families.size() > 1)
   {
      shared.sharingMode = VK_SHARING_MODE_CONCURRENT;
      shared.queueFamilyIndexCount = uint32_t(families.size());
      shared.pQueueFamilyIndices = families.data();
   }
   auto allocated = Resources::Allocator::Vulkan::Allocate(Resources::Database::Vulkan::GetOwner(dispatch), shared);
   return allocated ? std::optional(std::move(*allocated)) : std::nullopt;
}

VkImageCreateInfo GetCopyInfo(const Image& image, VkFormat view_format, const VkImageSubresourceRange& range)
{
   return {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .flags = view_format != image.format ? VkImageCreateFlags(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) : 0,
      .imageType = image.type,
      .format = image.format,
      .extent = {std::max(image.extent.width >> range.baseMipLevel, 1u), std::max(image.extent.height >> range.baseMipLevel, 1u),
         std::max(image.extent.depth >> range.baseMipLevel, 1u)},
      .mipLevels = range.levelCount,
      .arrayLayers = image.type == VK_IMAGE_TYPE_3D ? 1 : range.layerCount, // A view of a volume can have its slices as layers
      .samples = image.samples,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
   };
}

std::optional<std::string> GetSplitError(const CommandBuffer& recorded, bool in_pass)
{
   const CommandBuffer::State& state = recorded.state;
   if (state.inherited_pass)
      return "the draw is in a secondary command buffer's render pass, which can't be split";
   if (state.queries > 0)
      return "the draw is in a query, which can't be split";
   if (in_pass && !state.splittable)
      return state.unsplittable.empty() ? std::string() : std::format("the draw's render pass can't be split: {}", state.unsplittable);
   return std::nullopt;
}

std::string_view GetCopyError(const DeviceDispatch& dispatch, const CommandBuffer& recorded, const Image& image, VkImageAspectFlagBits aspect)
{
   if (!image.readable)
      return "the image can't be copied from (a transient attachment, or created with a structure chain)";
   if ((aspect != VK_IMAGE_ASPECT_COLOR_BIT || image.samples != VK_SAMPLE_COUNT_1_BIT) && std::ranges::contains(dispatch.creation.compute_families, recorded.queue_family))
      return "a depth or multisampled image can't be copied on a queue without graphics";
   return {};
}

void RecordCopy(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Image& image, const VkImageSubresourceRange& range, VkImageLayout layout,
   VkImage copy, const VkImageCreateInfo& info, VkImageAspectFlagBits aspect)
{
   const VkImageAspectFlags moved = Tracking::Vulkan::GetMovedAspects(image.format, layout, aspect);
   const uint32_t first_layer = image.type == VK_IMAGE_TYPE_3D ? 0 : range.baseArrayLayer;
   const VkImageSubresourceRange source = {moved, range.baseMipLevel, range.levelCount, first_layer, info.arrayLayers};
   const VkImageSubresourceRange target = {Utils::Format::Vulkan::GetAspects(image.format), 0, range.levelCount, 0, info.arrayLayers};
   MoveImage(dispatch, command_buffer, image.handle, source, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   MoveImage(dispatch, command_buffer, copy, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   std::vector<VkImageCopy> regions;
   for (uint32_t mip = 0; mip < range.levelCount; mip++)
   {
      regions.push_back({
         .srcSubresource = {VkImageAspectFlags(aspect), range.baseMipLevel + mip, first_layer, info.arrayLayers},
         .dstSubresource = {VkImageAspectFlags(aspect), mip, 0, info.arrayLayers},
         .extent = {std::max(info.extent.width >> mip, 1u), std::max(info.extent.height >> mip, 1u), std::max(info.extent.depth >> mip, 1u)},
      });
   }
   dispatch.functions.CmdCopyImage(command_buffer, image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()),
      regions.data());
   MoveImage(dispatch, command_buffer, copy, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   MoveImage(dispatch, command_buffer, image.handle, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout);
}
} // namespace Vulkan
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
