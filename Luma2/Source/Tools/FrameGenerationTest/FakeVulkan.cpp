// A vulkan-1.dll that FakeFfx.cpp imports from, so the test needs neither Vulkan's loader nor its SDK

#include <atomic>
#include <thread>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

namespace {
std::atomic<int> users = 0; // Of the game's queue
std::atomic<int> overlaps = 0;
} // namespace

// Every call on the game's queue is here for a moment: the library's below, the game's and Luma's from ProvidersTest.cpp
extern "C" __declspec(dllexport) void TestUseQueue(VkQueue queue)
{
   if (queue != reinterpret_cast<VkQueue>(uintptr_t(21)))
      return;
   if (users.fetch_add(1) != 0)
      overlaps++;
   std::this_thread::yield();
   users.fetch_sub(1);
}

extern "C" __declspec(dllexport) int TestGetOverlaps()
{
   return overlaps;
}

extern "C" __declspec(dllexport) VkResult VKAPI_CALL vkQueueSubmit(VkQueue queue, uint32_t, const VkSubmitInfo*, VkFence)
{
   TestUseQueue(queue);
   return VK_SUCCESS;
}

extern "C" __declspec(dllexport) VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue queue)
{
   TestUseQueue(queue);
   return VK_SUCCESS;
}

extern "C" __declspec(dllexport) VkResult VKAPI_CALL vkQueuePresentKHR(VkQueue, const VkPresentInfoKHR*)
{
   return VK_SUCCESS;
}

extern "C" __declspec(dllexport) VkResult VKAPI_CALL vkAcquireNextImageKHR(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*)
{
   return VK_SUCCESS;
}

extern "C" __declspec(dllexport) VkResult VKAPI_CALL vkDeviceWaitIdle(VkDevice)
{
   return VK_SUCCESS;
}
