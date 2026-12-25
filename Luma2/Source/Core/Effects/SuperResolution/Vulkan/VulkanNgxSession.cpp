#include "Effects/SuperResolution/Vulkan/VulkanNgxSession.hpp"

#include <mutex>
#include <set>

#include "Compatibility/CompatibilityModule.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Effects {
namespace SR {
namespace Vulkan {
namespace NgxSession {
namespace {
std::mutex calls_mutex;
std::mutex mutex;
std::multiset<VkDevice> users;
std::set<VkDevice> started; // NGX has objects of these
bool has_destroyed_device = false;
} // namespace

std::unique_lock<std::mutex> LockCalls()
{
   return std::unique_lock(calls_mutex);
}

bool AddUser(VkDevice device)
{
   std::scoped_lock lock(mutex);
   if (has_destroyed_device)
      return false;
   users.insert(device);
   return true;
}

void SetStarted(VkDevice device)
{
   std::scoped_lock lock(mutex);
   started.insert(device);
}

bool HasUsers()
{
   std::scoped_lock lock(mutex);
   return !users.empty();
}

bool RemoveUser(VkDevice device)
{
   std::scoped_lock lock(mutex);
   const auto found = users.find(device);
   if (found == users.end())
      return false;
   users.erase(found);
   if (!users.empty() || has_destroyed_device || Compatibility::HasGameVulkanNgx() || Compatibility::HasGameStreamline())
      return false;
   started.clear();
   return true;
}

void OnDestroyDevice(VkDevice device)
{
   std::scoped_lock lock(mutex);
   if (started.erase(device) == 0)
      return;
   has_destroyed_device = true;
   Log::Warning("SR: something else uses NGX, so it couldn't be shut down with its Vulkan device: no DLSS on the next devices until the game is restarted");
}
} // namespace NgxSession
} // namespace Vulkan
} // namespace SR
} // namespace Effects
} // namespace Luma
