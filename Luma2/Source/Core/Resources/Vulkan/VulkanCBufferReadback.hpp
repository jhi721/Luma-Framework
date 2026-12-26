#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include "Common/ShaderStage.hpp"
#include "Resources/CBufferReadback.hpp"

namespace Luma {
namespace Resources {
namespace CBufferReadback {
// Reads the game's buffers of any kind. One the CPU has mapped is read directly, as it is now. Of any other one the GPU makes a copy, which needs
// Bindings::Options::read_buffers. Nothing waits for the GPU. False, with one log for each buffer and reason, if the buffer can't be read.
// A command buffer here is the one of a Game::Vulkan::Call.
namespace Vulkan {
class Copy;

// Mapped buffers only
bool ReadBytes(VkDevice device, VkBuffer buffer, VkDeviceSize byte_offset, std::span<std::byte> out);
// What isn't mapped is copied where the command buffer is now, in a render pass right after it, and `out` is the last such copy that is done: some
// frames old, and false until there is one. Call it for the same range every frame.
bool ReadBytes(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize byte_offset, std::span<std::byte> out);
// The same of what is bound, from its dynamic offset on. A copy is given back to the pipeline and the binding it was made for, whatever buffer is bound
// there next: read one call a frame of a pipeline.
bool ReadBytes(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, VkDeviceSize byte_offset, std::span<std::byte> out);

// The same of the buffer whose address the game pushed at `push_offset`
bool ReadPushedBytes(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t push_offset, VkDeviceSize byte_offset, std::span<std::byte> out);

// What the call being recorded reads, not a frame that is over: from the source of the copy that uploads it, or the buffer itself where the CPU has it
// mapped (Tracking::Vulkan::Uploads). Needs Bindings::Options::track_uploads. False, with nothing written, when that isn't certain.
bool ReadNow(VkCommandBuffer command_buffer, ShaderStage stage, uint32_t set, uint32_t binding, VkDeviceSize byte_offset, std::span<std::byte> out);
bool ReadPushedNow(VkCommandBuffer command_buffer, uint32_t push_offset, VkDeviceSize byte_offset, std::span<std::byte> out);

template <typename T, typename... Args>
std::optional<T> Read(Args... args)
{
   return Detail::ReadValue<T>([&](std::span<std::byte> out) { return ReadBytes(args..., out); });
}

// One copy to ask for by itself, of a mapped buffer too. Null, with a log, if it can't be made.
std::shared_ptr<Copy> RecordCopy(VkCommandBuffer command_buffer, VkBuffer source, VkDeviceSize byte_offset, VkDeviceSize size);
// Any thread: its first bytes once the GPU made it. False until then, and for good if the command buffer is never submitted.
bool TryReadCopy(const std::shared_ptr<Copy>& copy, std::span<std::byte> out);
} // namespace Vulkan
} // namespace CBufferReadback
} // namespace Resources
} // namespace Luma
