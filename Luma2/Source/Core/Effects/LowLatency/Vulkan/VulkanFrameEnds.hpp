#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>

#include "Effects/LowLatency/PresentPacer.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
struct VulkanPresent
{
   const Hooks::Vulkan::DeviceDispatch& dispatch;
   VkQueue queue = VK_NULL_HANDLE;
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   uint32_t image_index = 0;
   std::span<const VkSemaphore> wait_semaphores;
   // Set by FrameEnds::Signal: what the present waits for instead
   VkSemaphore signaled = VK_NULL_HANDLE;
};

// An empty submission between the frame's work and its present. It takes the present's semaphores, as the game may draw on another queue.
class VulkanFrameEnds final : public FrameEnds
{
public:
   // `dispatch` lives longer than this. Null if a fence can't be created.
   static std::unique_ptr<VulkanFrameEnds> Create(const Hooks::Vulkan::DeviceDispatch& dispatch);
   ~VulkanFrameEnds() override;
   VulkanFrameEnds(const VulkanFrameEnds&) = delete;
   VulkanFrameEnds& operator=(const VulkanFrameEnds&) = delete;

   bool Signal(const PresentQueue& queue, uint64_t id) override;
   bool Wait(uint64_t id, HANDLE stop_event) override;

private:
   explicit VulkanFrameEnds(const Hooks::Vulkan::DeviceDispatch& dispatch) : dispatch(dispatch) {}

   const Hooks::Vulkan::DeviceDispatch& dispatch;
   std::array<VkFence, 8> fences = {}; // By ID
   HANDLE submitted_event = nullptr;
   std::atomic<uint64_t> submitted_id = 0;
   std::atomic<uint64_t> waited_id = 0;
};
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
