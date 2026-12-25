#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "Effects/LowLatency/NvapiReflex.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
// Reflex through VK_NV_low_latency2, for a swapchain made with its low latency mode. The driver finds a frame's markers by the ID of its
// present: the session's, or the game's own where it presents with some.
class VulkanReflex final : public DriverReflex
{
public:
   VulkanReflex() = default;
   ~VulkanReflex() override;
   VulkanReflex(const VulkanReflex&) = delete;
   VulkanReflex& operator=(const VulkanReflex&) = delete;

   // The swapchain it works on. `new_dispatch` lives longer than this, null for a swapchain Reflex doesn't work with.
   void SetTarget(const Hooks::Vulkan::DeviceDispatch* new_dispatch, VkSwapchainKHR new_swapchain, HWND new_window);
   // For each present: the ID to present with, if there's any to add. `game_id` is the game's own, 0 without.
   std::optional<uint64_t> GetPresentId(uint64_t game_id);

   std::optional<ReflexSleepStatus> GetSleepStatus() override;
   bool SetMode(Mode new_mode) override;
   void Sleep() override;
   void Mark(ReflexMarker marker, uint64_t frame_id) override;
   std::vector<ReflexFrameReport> GetReports() override;
   bool WatchOtherSleeps() override;
   uint32_t GetOtherSleeps() override;

   // The game called one of the extension's functions: it has its own Reflex. Any thread.
   static void CountGameCall();

private:
   const Hooks::Vulkan::DeviceDispatch* dispatch = nullptr;
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   // Signaled by the driver when a sleep is over
   VkSemaphore semaphore = VK_NULL_HANDLE;
   uint64_t sleep_value = 0;
   // The extension can't be asked for them
   Mode mode = Mode::Off;
   bool slept = false;
   // A frame's ID minus its present's
   uint64_t id_offset = 0;
   uint64_t last_game_id = 0;
   uint64_t marked_frame_id = 0; // 0 once presented
   uint64_t last_frame_id = 0;
};
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
