#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>

#include "Resources/Resources.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"

namespace Luma {
namespace Trace {
namespace Readback {
namespace Vulkan {
using Trace::Vulkan::CommandBuffer;
using Trace::Vulkan::DeviceDispatch;
using Trace::Vulkan::Pipeline;

// Whether a call of the game's is armed: its render pass is then begun so that it can be split
bool HasCallTarget();
// After each call while armed: copies the views of the armed one, or leaves them for ReadDeferred
void ReadAfterCall(const DeviceDispatch& dispatch, CommandBuffer& recorded, const Pipeline& pipeline);
// Where a pass can be split again, after a query: copies the views of the armed call that was in it
void ReadDeferred(const DeviceDispatch& dispatch, CommandBuffer& recorded);
// Runs the secondary command buffers, with the copies of an armed call in one of them after it. False if there is none: nothing was run.
bool ExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries);

// An image of a pass of Luma's, in its layout after it, or a buffer
struct PassView
{
   ViewKind kind = ViewKind::RenderTarget;
   uint32_t slot = 0;
   const Resources::Database::Vulkan::Image* image = nullptr;
   uint32_t space = 0;
   Resources::Database::Vulkan::Buffer buffer;
   VkFormat format = VK_FORMAT_UNDEFINED; // Of a typed one
};

// As the dev tools copy it, whether it's Luma's or the game's
Trace::Vulkan::ImageView Describe(const DeviceDispatch& dispatch, const Resources::Database::Vulkan::Image& image);
Trace::Vulkan::BoundView DescribeBuffer(const DeviceDispatch& dispatch, const PassView& view);
// Or that the pass has none there
std::expected<const PassView*, std::string> FindView(std::string_view pass, std::span<const PassView> views, ViewKind kind, uint32_t slot, uint32_t space = 0);

// After each pass of Luma's, outside a render pass: copies the views of the armed one
void ReadAfterPass(const DeviceDispatch& dispatch, CommandBuffer& recorded, std::string_view name, std::span<const PassView> views);
// Before a submit: the descriptors of the copied calls that weren't in memory yet are now
void OnSubmit(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers);
// After a submit succeeded
void OnSubmitted(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers);
// Before the game records a command buffer again or frees it: the GPU is done with it, so its copies can go. Null for a whole pool's.
void OnRetired(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint64_t pool);

struct PresentedImage
{
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   uint32_t image_index = 0;
   VkImageLayout layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
};

// Presenting thread, with the present's swapchains in its order. The armed read of the swapchain or a texture of Luma's waits for the present's semaphores in its place: the semaphore to wait for instead, or null.
VkSemaphore ReadBack(const DeviceDispatch& dispatch, VkQueue queue, std::span<const PresentedImage> presented, std::span<const VkSemaphore> wait_semaphores);

// While the device lives
void OnDestroyDevice(const DeviceDispatch& dispatch);
} // namespace Vulkan
} // namespace Readback
} // namespace Trace
} // namespace Luma
#endif
