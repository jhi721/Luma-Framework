#pragma once

#include <mutex>

#include <vulkan/vulkan_core.h>

namespace Luma {
namespace Effects {
namespace SR {
namespace Vulkan {
// Who uses NGX on Vulkan. It's one for the process, and shutting it down on a device ends it for the others. NGX of D3D is another one.
namespace NgxSession {
// NGX isn't thread safe, and the threads that use it are the game's: DXVK records on one and presents on others. Held only during NGX's own calls, and
// Streamline's that start or end it.
[[nodiscard]] std::unique_lock<std::mutex> LockCalls();

// Before NGX starts on the device, once per user of it (super resolution, Luma's Streamline). False when NGX still has the objects of a
// destroyed device: it would use them on this one.
bool AddUser(VkDevice device);
// Once NGX has started for the user: it has objects of the device from then on
void SetStarted(VkDevice device);
// Under LockCalls. While there are any, NGX must not be shut down for the game (see SetStarted for its device, whose objects stay).
bool HasUsers();
// True for the last one: it must shut NGX down then, on this device. It must not otherwise.
bool RemoveUser(VkDevice device);
// After its users are gone
void OnDestroyDevice(VkDevice device);
} // namespace NgxSession
} // namespace Vulkan
} // namespace SR
} // namespace Effects
} // namespace Luma
