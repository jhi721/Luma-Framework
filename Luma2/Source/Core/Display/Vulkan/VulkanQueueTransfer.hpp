#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "Display/Vulkan/VulkanSwapchain.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Display {
namespace Swapchain {
namespace Vulkan {
// For a present on a queue without graphics: its images go to the game's graphics queue for Luma's drawing, and back. On any other queue it does nothing.
// Presenting thread, for one present.
class QueueTransfer
{
public:
   QueueTransfer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue present_queue);
   QueueTransfer(const QueueTransfer&) = delete;
   QueueTransfer& operator=(const QueueTransfer&) = delete;

   // Every image of the present, before Begin
   void Add(const SwapchainInfo& swapchain, uint32_t image_index);
   // Both return what comes next waits for in place of `wait_semaphores`, null when nothing was submitted
   VkSemaphore Begin(std::span<const VkSemaphore> wait_semaphores);
   VkSemaphore End(std::span<const VkSemaphore> wait_semaphores);
   // The swapchain's own image, which composition has now written on the graphics queue, goes back too
   void OnComposed(VkSwapchainKHR swapchain);

   // Between them: the present's queue or the graphics one. Null when Luma can't draw (logged).
   VkQueue GetDrawQueue() const { return draw_queue; }

private:
   struct Image
   {
      VkSwapchainKHR swapchain = VK_NULL_HANDLE;
      uint32_t index = 0;
      VkImage game = VK_NULL_HANDLE; // What the game drew to
      VkImage composed = VK_NULL_HANDLE; // The swapchain's own, if that isn't it
      bool concurrent = false; // It belongs to every family already
      bool is_composed = false;
   };

   // To the graphics queue, or back. `semaphore`: the last one signaled, also after an error halfway.
   bool Move(bool back, std::span<const VkSemaphore> wait_semaphores, VkSemaphore& semaphore);

   const Hooks::Vulkan::DeviceDispatch& dispatch;
   VkQueue present_queue = VK_NULL_HANDLE;
   VkQueue draw_queue = VK_NULL_HANDLE;
   bool active = false;
   uint32_t first_index = 0; // Of the first swapchain's image: the objects of the submits are its
   std::vector<Image> images;
};

// Whether the GPU is done with its work for the swapchain, after at most that long
bool WaitForTransfer(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout_ns);
// While the device lives. Wait for their work.
void RemoveTransfer(VkDevice device, VkSwapchainKHR swapchain);
void RemoveTransfers(VkDevice device);
} // namespace Vulkan
} // namespace Swapchain
} // namespace Display
} // namespace Luma
