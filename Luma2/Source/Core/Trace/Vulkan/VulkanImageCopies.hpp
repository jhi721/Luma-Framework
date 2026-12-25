#pragma once

#if DEVELOPMENT
#include <optional>
#include <string>
#include <string_view>

#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

// Copies of the game's images on its command buffers, for the debug draw
namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

// For all of the device's queue families: a game's compute queue can write what composition reads. Null when the device doesn't support it.
std::optional<Resources::Allocator::Vulkan::AllocatedImage> CreateImage(const DeviceDispatch& dispatch, const VkImageCreateInfo& info);
// What RecordCopy copies the range of the image to, for views of `view_format`
VkImageCreateInfo GetCopyInfo(const Tracking::Vulkan::Image& image, VkFormat view_format, const VkImageSubresourceRange& range);
// Why nothing can be recorded outside of the pass the command buffer is in. Empty text: it was begun before the target was picked, the next frame's can.
std::optional<std::string> GetSplitError(const Tracking::Vulkan::CommandBuffer& recorded, bool in_pass);
// Why the image can't be copied, empty if it can
std::string_view GetCopyError(const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& recorded, const Tracking::Vulkan::Image& image, VkImageAspectFlagBits aspect);
// The range of an image in `layout`, to one created with `info`, which is GetCopyInfo's. Outside of a pass. The copy is left in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL.
void RecordCopy(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Tracking::Vulkan::Image& image, const VkImageSubresourceRange& range, VkImageLayout layout,
   VkImage copy, const VkImageCreateInfo& info, VkImageAspectFlagBits aspect);
} // namespace Vulkan
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
