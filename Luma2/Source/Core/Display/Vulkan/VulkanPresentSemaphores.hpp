#pragma once

#include <cstdint>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Display {
namespace Swapchain {
namespace Vulkan {
enum class PresentWork : uint32_t
{
   FramePacer,
   Overlay,
};

// Null if it can't be created. No fence tells when the present is done with it: it stays until the swapchain is gone.
VkSemaphore GetPresentSemaphore(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain, PresentWork work, uint32_t image_index);

// After the work's end, while the device lives
void DestroyPresentSemaphores(VkDevice device, VkSwapchainKHR swapchain);
void DestroyPresentSemaphores(VkDevice device);
} // namespace Vulkan
} // namespace Swapchain
} // namespace Display
} // namespace Luma
