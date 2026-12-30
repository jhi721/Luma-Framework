#pragma once

#include <cstdint>
#include <span>

#include "Display/Vulkan/VulkanSwapchain.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
namespace Vulkan {
// Around the game's present, on its thread, on the outside of all of Luma's work. Only for a device's first swapchain, the one that replaced it in
// its window, or frame generation's, so there's one sleep per frame. Other windows can be presented on other threads meanwhile. Returns what the present waits for in place of `wait_semaphores`, null when they stay.
VkSemaphore BeginPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, const Display::Swapchain::Vulkan::SwapchainInfo& swapchain, uint32_t image_index,
   std::span<const VkSemaphore> wait_semaphores);
// With the swapchains the game presented
void FinishPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, const VkPresentInfoKHR& present);

// DXVK: the frames are the game's D3D presents, which already have the sleep. Known where Luma's low latency is enabled.
bool HasD3DPresents();

// For the present itself, once and after its BeginPresent: adds the ID of Reflex's markers of this frame, unless the game can present with its own.
// `ids` lives as long as `present`, its values until the thread's next call.
void AddPresentId(const Hooks::Vulkan::DeviceDispatch& dispatch, VkPresentInfoKHR& present, VkPresentIdKHR& ids);

// Before it's destroyed, and while the device lives
void OnSwapchainDestroyed(VkDevice device, VkSwapchainKHR swapchain);
void ReleaseDeviceObjects(VkDevice device);

// The game called one of VK_NV_low_latency2's functions: it has its own Reflex, which Luma leaves alone. Any thread.
void CountGameCall();
} // namespace Vulkan
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
