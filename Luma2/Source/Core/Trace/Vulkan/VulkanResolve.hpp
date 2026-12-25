#pragma once

#if DEVELOPMENT
#include <expected>
#include <string>
#include <vector>

#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Trace/Vulkan/VulkanStates.hpp"

// Multisampled images can't be copied to a buffer: a readback resolves them to an image of Luma's first
namespace Luma {
namespace Trace {
namespace Readback {
namespace Vulkan {
struct Resolved
{
   Resources::Allocator::Vulkan::AllocatedImage image; // In VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, the layers of the range from 0 on
   std::vector<Resources::Vulkan::Owned> objects; // Of a depth one, which only a pass can resolve
};

// To keep until the GPU is done with it. Records the resolve of the image's `range`, which is in `layout`, on a command buffer of a graphics queue and outside a render pass: the
// average of a color's samples (an integer format's first one), a depth's or a stencil's first one
std::expected<Resolved, std::string> Resolve(const Trace::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Trace::Vulkan::Image& image,
   const VkImageSubresourceRange& range, VkImageLayout layout);
} // namespace Vulkan
} // namespace Readback
} // namespace Trace
} // namespace Luma
#endif
