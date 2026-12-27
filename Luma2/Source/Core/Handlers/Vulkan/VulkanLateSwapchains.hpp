#pragma once

#include <cstdint>
#include <optional>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

// Swapchains the game destroyed while the GPU still had Luma's work for them, which can come after work of the game's that waits for the game itself (a
// timeline semaphore the host signals): neither may the game wait for it in its call, nor what the work uses be destroyed. They go when it's over.
namespace Luma {
namespace Handlers {
namespace Vulkan {
// Whether the GPU is done with Luma's work for its presents, after about that long: before that nothing of it may be destroyed. Defined in VulkanHandlers.cpp, with the features that
// have such work, and declared here for TakeFinished: VulkanHandlers.hpp is what the hooks call.
bool WaitForSwapchain(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout_ns);

namespace LateSwapchains {
struct Entry
{
   VkDevice device = VK_NULL_HANDLE;
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   VkSurfaceKHR surface = VK_NULL_HANDLE;
   std::optional<VkAllocationCallbacks> allocator; // The game's own, which it keeps for as long as the device
   bool replaced = false; // By another one, which has the window
};

void Add(const Entry& entry);
// One whose work is over after at most that long, which is the caller's to destroy. Null stands for any device or surface. Costs nothing while there is none.
std::optional<Entry> TakeFinished(VkDevice device, VkSurfaceKHR surface, uint64_t timeout_ns);
bool Has(VkSurfaceKHR surface);
// The one that still has the surface's window, for the next one to replace: null without
VkSwapchainKHR Replace(VkSurfaceKHR surface);
} // namespace LateSwapchains
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
