#pragma once

#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"

// Splits a game's command buffer in two, for a helper process that works between the halves. The game keeps its handle: from the split on its
// commands go to a command buffer of Luma's (Hooks/Vulkan/VulkanSplitHooks.cpp), submitted right after its own in a batch of its own.
// A library that records by itself (NGX, FidelityFX, XeSS) needs GetRecorded's handle, not the game's.
namespace Luma {
namespace Tracking {
namespace Vulkan {
namespace Splits {
// Luma's command buffers that a game's goes on in, one after another. They last as long as its recording.
struct Parts
{
   VkCommandPool pool = VK_NULL_HANDLE; // For them alone: each game's may be recorded on another thread
   uint32_t queue_family = UINT32_MAX;
   std::vector<VkCommandBuffer> handles; // Allocated from it
   size_t used = 0; // Of them, in this recording
   VkResult result = VK_SUCCESS; // The first error of ending a part, for the game's vkEndCommandBuffer
};

struct DeviceState
{
   Hooks::Vulkan::DeviceFunctions driver; // DeviceDispatch::functions without the redirection
   Hooks::Vulkan::SplitFunctions others;

   std::mutex mutex; // For the rest
   std::vector<Parts> free;
   std::vector<VkCommandPool> pools; // All of them
   bool destroyed = false;
   size_t checked = 0; // Of the names VulkanSplitHooks.cpp keeps
   std::string unknown; // A command the game may record without Luma seeing it
};

// By the game's module, before there's a device. Without it nothing is redirected, hooked or kept.
void SetEnabled(bool enabled);
bool IsEnabled();

// After Tracking::Vulkan's, ahead of all that copies the device's functions
void OnCreateDevice(VkDevice device);
// After Tracking::Vulkan's
void OnDestroyDevice(const DeviceDispatch& dispatch);

// Why Split would refuse, empty if it can
std::string GetSplitError(const DeviceDispatch& dispatch, const CommandBuffer& command_buffer);
// Outside of a render pass (Draw::Vulkan::LeaveRenderPass). What the game bound is bound again. A failure changes nothing.
std::expected<void, std::string> Split(const DeviceDispatch& dispatch, CommandBuffer& command_buffer);
// Where its commands go now: itself without a split
VkCommandBuffer GetRecorded(const CommandBuffer& command_buffer);

struct SemaphoreValue
{
   VkSemaphore semaphore = VK_NULL_HANDLE; // A timeline one
   uint64_t value = 0;
};

// What another process does between two parts
struct Handoff
{
   std::vector<SemaphoreValue> before_waits, before_signals; // Of the batch that ends at the split
   std::vector<SemaphoreValue> after_waits, after_signals; // Of the next one
};

// The parts a command buffer goes on in, none for one that isn't split
using GetParts = std::function<std::span<const VkCommandBuffer>(VkCommandBuffer command_buffer)>;
// Asked once for each part, in the order of the batches: null where nothing happens before it
using GetHandoff = std::function<const Handoff*(VkCommandBuffer part)>;
// The game's batches, cut where their command buffers are. The waits stay on the first batch and the signals on the last. The submission order
// alone keeps the halves apart, as it did their commands. What they point to is the game's or in `arena`.
std::vector<VkSubmitInfo> GetBatches(std::span<const VkSubmitInfo> submits, const GetParts& get_parts, Utils::Vulkan::Arena& arena, const GetHandoff& get_handoff = {});
std::vector<VkSubmitInfo2> GetBatches(std::span<const VkSubmitInfo2> submits, const GetParts& get_parts, Utils::Vulkan::Arena& arena, const GetHandoff& get_handoff = {});
// The chain of a submit that has other command buffers than the game's: `places` are those in the game's list whose cards (VkDeviceGroupSubmitInfo) each
// runs on. vkQueueSubmit2's tell it themselves.
const void* FitChain(const VkSubmitInfo& submit, std::span<const uint32_t> places, Utils::Vulkan::Arena& arena);
const void* FitChain(const VkSubmitInfo2& submit, std::span<const uint32_t> places, Utils::Vulkan::Arena& arena);
// Of an item of a submit's list
VkCommandBuffer GetHandle(VkCommandBuffer item);
VkCommandBuffer GetHandle(const VkCommandBufferSubmitInfo& item);
// Of the device's command buffers. Empty when none is split.
std::vector<VkSubmitInfo> GetBatches(const DeviceDispatch& dispatch, std::span<const VkSubmitInfo> submits, Utils::Vulkan::Arena& arena, const GetHandoff& get_handoff = {});
std::vector<VkSubmitInfo2> GetBatches(const DeviceDispatch& dispatch, std::span<const VkSubmitInfo2> submits, Utils::Vulkan::Arena& arena, const GetHandoff& get_handoff = {});
} // namespace Splits
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
