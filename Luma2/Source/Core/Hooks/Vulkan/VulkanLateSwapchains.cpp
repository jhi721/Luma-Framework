#include "Hooks/Vulkan/VulkanLateSwapchains.hpp"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <mutex>
#include <vector>

#include "Handlers/Vulkan/VulkanHandlers.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace LateSwapchains {
namespace {
std::atomic<bool> has_any = false;
std::mutex mutex;
std::vector<Entry> entries;
} // namespace

void Add(const Entry& entry)
{
   std::scoped_lock lock(mutex);
   entries.push_back(entry);
   has_any = true;
}

std::optional<Entry> TakeFinished(VkDevice device, VkSurfaceKHR surface, uint64_t timeout_ns)
{
   if (!has_any)
      return std::nullopt;
   // Not while it waits: another thread may present meanwhile
   std::vector<Entry> found;
   {
      std::scoped_lock lock(mutex);
      std::ranges::copy_if(entries, std::back_inserter(found), [&](const Entry& entry) {
         return (device == VK_NULL_HANDLE || entry.device == device) && (surface == VK_NULL_HANDLE || entry.surface == surface);
      });
   }
   for (const Entry& entry : found)
   {
      if (!Handlers::Vulkan::WaitForSwapchain(entry.device, entry.swapchain, timeout_ns))
         continue;
      std::scoped_lock lock(mutex);
      const bool is_ours = std::erase_if(entries, [&](const Entry& other) { return other.device == entry.device && other.swapchain == entry.swapchain; }) != 0;
      has_any = !entries.empty();
      if (is_ours)
         return entry;
   }
   return std::nullopt;
}

bool Has(VkSurfaceKHR surface)
{
   std::scoped_lock lock(mutex);
   return std::ranges::contains(entries, surface, &Entry::surface);
}

VkSwapchainKHR Replace(VkSurfaceKHR surface)
{
   if (!has_any)
      return VK_NULL_HANDLE;
   std::scoped_lock lock(mutex);
   const auto found = std::ranges::find_if(entries, [&](const Entry& entry) { return entry.surface == surface && !entry.replaced; });
   if (found == entries.end())
      return VK_NULL_HANDLE;
   found->replaced = true;
   return found->swapchain;
}
} // namespace LateSwapchains
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
