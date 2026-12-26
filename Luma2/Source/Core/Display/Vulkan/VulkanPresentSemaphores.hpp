#pragma once

#include <cstdint>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Display {
namespace Swapchain {
namespace Vulkan {
// Whose work a present waits for
enum class PresentWork : uint32_t
{
   FramePacer,
   Overlay,
};

// The semaphore to signal at the work's end, for the present of the image to wait for. It's free again once the game has acquired the image again,
// which no fence tells: it stays until the swapchain is gone, whatever its user does meanwhile. Null if it can't be created.
VkSemaphore GetPresentSemaphore(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain, PresentWork work, uint32_t image_index);

// After the work's end, while the device lives
void DestroyPresentSemaphores(VkDevice device, VkSwapchainKHR swapchain);
void DestroyPresentSemaphores(VkDevice device);
} // namespace Vulkan
} // namespace Swapchain
} // namespace Display
} // namespace Luma
