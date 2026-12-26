#pragma once

#include <cstdint>
#include <vector>

#include <Windows.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include "Display/Vulkan/VulkanSwapchain.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PostCreateDevice(VkDevice device, VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch);
void OnDeviceDestroyed(VkDevice device);

// What Luma's graphics work needs of its images, and Game::Events::on_create_swapchain, which may change `info`. `families` lives as long as `info`.
// Returns whether the mod wants the game's exclusive fullscreen replaced.
bool PreCreateSwapchain(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainCreateInfoKHR& info, std::vector<uint32_t>& families);
// `game` is what the game asked for
void PostCreateSwapchain(const Hooks::Vulkan::DeviceDispatch& dispatch, const Display::Swapchain::Vulkan::SwapchainInfo& info, const VkSwapchainCreateInfoKHR& game);
void OnDestroySwapchain(VkDevice device, VkSwapchainKHR swapchain);
// Whether the GPU is done with Luma's work for its presents, after about that long: before that nothing of it may be destroyed
bool WaitForSwapchain(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout_ns);
// After one is gone that no other replaces: the last one's monitor gets its own output mode back
void ReleaseOutput();

// Runs per-frame Core work, Game::Events::on_present, and draws Luma's composition and overlay on every swapchain of the present.
// Returns the semaphore the present has to wait for instead of its own if work was submitted, else VK_NULL_HANDLE.
VkSemaphore PrePresent(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, const VkPresentInfoKHR& present);

// Around the present that comes out below ReShade's layer, inside the one PrePresent was for: the overlay and the end of Luma's present work, which
// PrePresent left for it. `present` is what the next layer gets. Nothing for another present.
class PresentBelowReShade
{
public:
   PresentBelowReShade(VkQueue queue, VkPresentInfoKHR& present);
   PresentBelowReShade(const PresentBelowReShade&) = delete;
   PresentBelowReShade& operator=(const PresentBelowReShade&) = delete;

private:
   VkSemaphore semaphore = VK_NULL_HANDLE;
};

// Game::Events::on_post_present, for a present that succeeded
void PostPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, const VkPresentInfoKHR& present, VkResult result);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
