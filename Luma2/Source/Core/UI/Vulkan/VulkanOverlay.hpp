#pragma once

#include <cstdint>
#include <span>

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
namespace UI {
namespace Vulkan {
// Attaches the ImGui renderer to the first eligible Vulkan swapchain and draws the overlay before vkQueuePresentKHR. Returns the semaphore the present waits on, or VK_NULL_HANDLE if nothing was drawn.
VkSemaphore DrawOverlay(const Hooks::Vulkan::DeviceDispatch& dispatch, const Display::Swapchain::Vulkan::SwapchainInfo& swapchain, VkQueue queue,
   uint32_t image_index, std::span<const VkSemaphore> wait_semaphores);

// After the present of the swapchains, whatever its result: the overlay's own windows when it's detached from the game's
void RenderDetachedOverlay(std::span<const VkSwapchainKHR> swapchains);

void DetachFromSwapchain(VkSwapchainKHR swapchain);
void DetachFromDevice(VkDevice device);
VkSwapchainKHR GetSwapchain();
} // namespace Vulkan
} // namespace UI
} // namespace Luma
