#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Resources/Vulkan/VulkanCBufferReadback.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

// The hooks' part of VulkanCBufferReadback.hpp
namespace Luma {
namespace Resources {
namespace CBufferReadback {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

// Whether anything copies the game's buffers: its module, its motion vectors (what the last frame's were) or the dev tools
bool IsNeeded();
void OnCreateDevice(VkDevice device);
// While the device lives, after the command buffers are forgotten (Tracking::Vulkan)
void OnDestroyDevice(const DeviceDispatch& dispatch);

// The game's buffer with the usage a copy needs, when something copies them. The memory requirements of both can differ: every function that takes a
// create info gets this one.
class BufferRequest
{
public:
   explicit BufferRequest(const VkBufferCreateInfo& game);
   BufferRequest(const BufferRequest&) = delete;
   BufferRequest& operator=(const BufferRequest&) = delete;

   const VkBufferCreateInfo& Get() const { return info; }

private:
   VkBufferCreateInfo info;
   VkBufferUsageFlags2CreateInfoKHR usage = {};
};

// Why the range can't be copied on any queue, empty if it can
std::string GetCopyError(const Tracking::Vulkan::Buffer& buffer, VkDeviceSize offset, VkDeviceSize size);
// RecordCopy of a buffer that was found, whatever the game's module asked for
std::shared_ptr<Copy> RecordCopy(const DeviceDispatch& dispatch, Tracking::Vulkan::CommandBuffer& command_buffer,
   const std::shared_ptr<const Tracking::Vulkan::Buffer>& source, VkDeviceSize offset, VkDeviceSize size);

// ---- The game's commands, on the thread recording them ----

// Once the pass is over
void OnEndPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// The primary command buffer makes the secondaries' copies, and those they left for after its pass
void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries);
void OnEndCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void OnBarriers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkBufferMemoryBarrier> barriers);
void OnBarriers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDependencyInfo& info);

// ---- The game's submissions ----

// Before one, as the game may record them again once the GPU ran them: the copies it makes
std::vector<std::shared_ptr<Copy>> OnSubmit(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers);
// After it, in the same turn of the queue
void OnSubmitted(const DeviceDispatch& dispatch, VkQueue queue, std::span<const std::shared_ptr<Copy>> copies);
} // namespace Vulkan
} // namespace CBufferReadback
} // namespace Resources
} // namespace Luma
