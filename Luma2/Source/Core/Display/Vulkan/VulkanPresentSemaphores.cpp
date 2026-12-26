#include "Display/Vulkan/VulkanPresentSemaphores.hpp"

#include <map>
#include <mutex>
#include <tuple>

namespace Luma {
namespace Display {
namespace Swapchain {
namespace Vulkan {
namespace {
struct Semaphore
{
   PFN_vkDestroySemaphore destroy = nullptr;
   VkSemaphore handle = VK_NULL_HANDLE;
};

std::mutex semaphores_mutex;
std::map<std::tuple<VkDevice, VkSwapchainKHR, PresentWork, uint32_t>, Semaphore> semaphores; // By image

void Destroy(auto&& is_gone)
{
   std::scoped_lock lock(semaphores_mutex);
   std::erase_if(semaphores, [&](const auto& entry) {
      const auto& [key, semaphore] = entry;
      const bool gone = is_gone(std::get<VkDevice>(key), std::get<VkSwapchainKHR>(key));
      if (gone)
         semaphore.destroy(std::get<VkDevice>(key), semaphore.handle, nullptr);
      return gone;
   });
}
} // namespace

VkSemaphore GetPresentSemaphore(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain, PresentWork work, uint32_t image_index)
{
   std::scoped_lock lock(semaphores_mutex);
   const auto [entry, added] = semaphores.try_emplace({dispatch.device, swapchain, work, image_index}, dispatch.functions.DestroySemaphore);
   const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   if (added && dispatch.functions.CreateSemaphore(dispatch.device, &info, nullptr, &entry->second.handle) != VK_SUCCESS)
   {
      semaphores.erase(entry);
      return VK_NULL_HANDLE;
   }
   return entry->second.handle;
}

void DestroyPresentSemaphores(VkDevice device, VkSwapchainKHR swapchain)
{
   Destroy([&](VkDevice owner, VkSwapchainKHR of) { return owner == device && of == swapchain; });
}

void DestroyPresentSemaphores(VkDevice device)
{
   Destroy([&](VkDevice owner, VkSwapchainKHR) { return owner == device; });
}
} // namespace Vulkan
} // namespace Swapchain
} // namespace Display
} // namespace Luma
