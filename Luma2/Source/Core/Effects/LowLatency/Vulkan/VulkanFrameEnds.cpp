#include "Effects/LowLatency/Vulkan/VulkanFrameEnds.hpp"

#include "Display/Vulkan/VulkanPresentSemaphores.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
std::unique_ptr<VulkanFrameEnds> VulkanFrameEnds::Create(const Hooks::Vulkan::DeviceDispatch& dispatch)
{
   std::unique_ptr<VulkanFrameEnds> ends(new VulkanFrameEnds(dispatch));
   ends->submitted_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   if (!ends->submitted_event)
      return nullptr;
   const VkFenceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   for (VkFence& fence : ends->fences)
   {
      if (dispatch.functions.CreateFence(dispatch.device, &info, nullptr, &fence) != VK_SUCCESS)
         return nullptr;
   }
   return ends;
}

VulkanFrameEnds::~VulkanFrameEnds()
{
   constexpr uint64_t MAX_WAIT_NS = 2'000'000'000;
   // The last submission's end is every one's. What a hung GPU may still use is left to the device.
   const uint64_t last = submitted_id;
   const bool ended = waited_id >= last || dispatch.functions.WaitForFences(dispatch.device, 1, &fences[last % fences.size()], VK_TRUE, MAX_WAIT_NS) != VK_TIMEOUT;
   if (ended)
   {
      for (const VkFence fence : fences)
         dispatch.functions.DestroyFence(dispatch.device, fence, nullptr);
   }
   if (submitted_event)
      CloseHandle(submitted_event);
}

bool VulkanFrameEnds::Signal(const PresentQueue& queue, uint64_t id)
{
   VulkanPresent& present = *std::get<VulkanPresent*>(queue);
   // The watcher is still at this fence's last frame
   if (id > waited_id.load(std::memory_order_acquire) + fences.size())
      return false;
   using namespace Display::Swapchain::Vulkan;
   const VkSemaphore semaphore = GetPresentSemaphore(dispatch, present.swapchain, PresentWork::FramePacer, present.image_index);
   if (semaphore == VK_NULL_HANDLE)
      return false;
   const VkFence fence = fences[id % fences.size()];
   if (dispatch.functions.ResetFences(dispatch.device, 1, &fence) != VK_SUCCESS)
      return false;
   if (Hooks::Vulkan::Submit(dispatch, present.queue, VK_NULL_HANDLE, present.wait_semaphores, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, semaphore, fence) != VK_SUCCESS)
      return false;
   present.signaled = semaphore;
   submitted_id.store(id, std::memory_order_release);
   SetEvent(submitted_event);
   return true;
}

bool VulkanFrameEnds::Wait(uint64_t id, HANDLE stop_event)
{
   constexpr uint64_t STOP_INTERVAL_NS = 50'000'000;
   const std::array events = {stop_event, submitted_event};
   while (submitted_id.load(std::memory_order_acquire) < id)
   {
      if (WaitForMultipleObjects(DWORD(events.size()), events.data(), FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
         return false;
   }
   VkResult result = VK_TIMEOUT;
   while (result == VK_TIMEOUT)
   {
      result = dispatch.functions.WaitForFences(dispatch.device, 1, &fences[id % fences.size()], VK_TRUE, STOP_INTERVAL_NS);
      if (result == VK_TIMEOUT && WaitForSingleObject(stop_event, 0) == WAIT_OBJECT_0)
         return false;
   }
   if (result != VK_SUCCESS)
      return false;
   waited_id.store(id, std::memory_order_release);
   return true;
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
