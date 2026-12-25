#pragma once

#include <optional>
#include <span>
#include <string>

#include "Tracking/Vulkan/VulkanCommands.hpp"

// Compute, copies and other targets aren't allowed in a render pass: the game's passes Luma may have to leave begin with a compatible one
// that can be ended after any of its draws and resumed
namespace Luma {
namespace Tracking {
namespace Vulkan {
// Whether a pass that begins now has draws Luma may leave it for: the game's module has callbacks for some, or the dev tools copy after one
bool HasEvents(const Objects& objects, const RenderPass* render_pass);

// After OnBeginRenderPass. Returns the pass to begin, the game's when it can't be split (extensions, subpasses that resolve).
VkRenderPass GetPassToBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkRenderPass render_pass);
// The same for dynamic rendering: `info` or one kept by the command buffer until the end
const VkRenderingInfo* GetRenderingToBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInfo* info);
// After the end of a render pass begun so: moves its attachments to the layouts the game's leaves them in
void FinishPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);

// Why Suspend would refuse, empty if it can: not in a pass, or in one that can be split
std::string GetSuspendError(const CommandBuffer& command_buffer);
// Why a pass of Luma's on the bind point can't be recorded now, empty if it can
std::string GetPassError(const CommandBuffer& command_buffer, VkPipelineBindPoint bind_point);
// Ends the game's pass if it's in one, going through the subpasses left. Its attachments stay in the layouts of the last subpass with each.
void Leave(const DeviceDispatch& dispatch, CommandBuffer& command_buffer);
// Leaves it, and everything before is done and visible to everything after
void Suspend(const DeviceDispatch& dispatch, CommandBuffer& command_buffer);
// Begins it again in the same subpass, if Suspend ended it. Pipelines, sets and dynamic state stay bound from one pass to the next.
void Resume(const DeviceDispatch& dispatch, CommandBuffer& command_buffer);
// The layout the image is in between the two, empty if it isn't an attachment of a render pass that can be split
std::optional<VkImageLayout> FindSuspendedLayout(const CommandBuffer::State& state, VkImage image, const VkImageSubresourceRange& range);

// The aspects that change layout with `aspect` of an image, which is in `layout`: a depth stencil image's go together, unless it's a
// layout of one of them
VkImageAspectFlags GetMovedAspects(VkFormat format, VkImageLayout layout, VkImageAspectFlagBits aspect);
// To another layout, after everything before and before everything after
VkImageMemoryBarrier GetMoveBarrier(VkImage image, const VkImageSubresourceRange& range, VkImageLayout from, VkImageLayout to);
void MoveImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage image, const VkImageSubresourceRange& range, VkImageLayout from,
   VkImageLayout to);
// Everything before is done and visible to everything after, with `moves` of images (GetMoveBarrier)
void Synchronize(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkImageMemoryBarrier> moves = {});
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
