#include "Hooks/DInput/DInputDevices.hpp"

#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "Hooks/HookManager.hpp"
#include "System/Modules.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Hooks {
namespace Input {
namespace DInput {
namespace {
// Never held while calling into DirectInput, the hooks' originals, Hooks::Declare or the log
std::shared_mutex mutex;

struct MethodHook
{
   std::string name; // The hook manager keeps a pointer to it: a map's values don't move
   void* first_target; // The only one the detour is hooked at
   void* original = nullptr; // Where Hooks::Declare writes it
   bool logged_skipped_target = false;
};

std::unordered_map<const void*, MethodHook> method_hooks_by_detour;

struct DeviceState
{
   DeviceKind kind = DeviceKind::Other;
   CooperativeLevel level; // The game's
   bool shared = false; // Made non exclusive for the overlay
   bool pending_acquire = false;
   ULONGLONG next_acquire_try = 0; // GetTickCount64
};

std::unordered_map<const void*, DeviceState> devices;
std::atomic<bool> has_exclusive_mouse = false; // Since the first one: devices are read a lot

// From dinput.h
constexpr DWORD EXCLUSIVE = 0x1; // DISCL_EXCLUSIVE
constexpr DWORD NON_EXCLUSIVE = 0x2; // DISCL_NONEXCLUSIVE

constexpr ULONGLONG ACQUIRE_INTERVAL_MS = 100;

CooperativeLevel GetLevel(const DeviceState& state)
{
   return state.shared ? CooperativeLevel{state.level.window, (state.level.flags & ~EXCLUSIVE) | NON_EXCLUSIVE} : state.level;
}

void* GetMethod(const void* object, size_t index)
{
   return (*reinterpret_cast<void* const* const*>(object))[index];
}
} // namespace

void SetDeviceKind(const void* device, DeviceKind kind)
{
   std::unique_lock lock(mutex);
   if (kind == DeviceKind::Other)
      devices.erase(device);
   else
      devices[device] = {.kind = kind};
}

DeviceKind GetDeviceKind(const void* device)
{
   std::shared_lock lock(mutex);
   const auto it = devices.find(device);
   return it != devices.end() ? it->second.kind : DeviceKind::Other;
}

CooperativeLevel SetGameLevel(const void* device, CooperativeLevel level, bool overlay_has_input, uint32_t version)
{
   const bool exclusive = (level.flags & EXCLUSIVE) != 0;
   if (exclusive && GetDeviceKind(device) == DeviceKind::Mouse && !has_exclusive_mouse.exchange(true))
      Log::Info("Hooks: the game's DirectInput {} mouse is exclusive, it's shared while the overlay is open", version);
   std::unique_lock lock(mutex);
   const auto it = devices.find(device);
   if (it == devices.end() || it->second.kind != DeviceKind::Mouse)
      return level;
   it->second.level = level;
   it->second.shared = exclusive && overlay_has_input;
   return GetLevel(it->second);
}

std::optional<CooperativeLevel> TakeLevelChange(const void* device, bool overlay_has_input)
{
   if (!has_exclusive_mouse)
      return std::nullopt;
   std::unique_lock lock(mutex);
   const auto it = devices.find(device);
   if (it == devices.end() || !(it->second.level.flags & EXCLUSIVE) || it->second.shared == overlay_has_input)
      return std::nullopt;
   it->second.shared = overlay_has_input;
   return GetLevel(it->second);
}

void SetPendingAcquire(const void* device, bool pending)
{
   std::unique_lock lock(mutex);
   const auto it = devices.find(device);
   if (it == devices.end())
      return;
   it->second.pending_acquire = pending;
   it->second.next_acquire_try = 0;
}

bool TakeAcquireTry(const void* device)
{
   if (!has_exclusive_mouse)
      return false;
   std::unique_lock lock(mutex);
   const auto it = devices.find(device);
   if (it == devices.end() || !it->second.pending_acquire)
      return false;
   const ULONGLONG now = GetTickCount64();
   if (now < it->second.next_acquire_try)
      return false;
   it->second.next_acquire_try = now + ACQUIRE_INTERVAL_MS;
   return true;
}

void HookMethod(const void* object, size_t index, void* detour, const char* name)
{
   void* const target = GetMethod(object, index);
   MethodHook* new_hook = nullptr;
   void* hooked_target = nullptr;
   {
      std::unique_lock lock(mutex);
      const auto [it, is_new] = method_hooks_by_detour.try_emplace(detour, MethodHook{name, target});
      if (is_new)
      {
         new_hook = &it->second;
      }
      else
      {
         // A second hook would give the detour two originals, and picking one by the object's vtable slot recurses once
         // another tool patched that slot (Steam's overlay, ReShade) and its code calls the hooked one
         if (it->second.first_target == target || it->second.logged_skipped_target)
            return;
         it->second.logged_skipped_target = true;
         hooked_target = it->second.first_target;
      }
   }
   if (hooked_target)
   {
      Log::Info("Hooks: {} isn't hooked again at {} in {}, its hook is at {} in {}: only the calls that reach that one are blocked", name,
         static_cast<const void*>(target), System::Modules::GetName(target), static_cast<const void*>(hooked_target), System::Modules::GetName(hooked_target));
      return;
   }
   // Through the hook manager, so it's verified and unhooked like the others. Interchangeable: the "A" and "W" interfaces (or two
   // versions) can share the method's code, whose first detour then handles both.
   const Hook hook = {AddressTarget{target, new_hook->name.c_str()}, detour, &new_hook->original, true};
   Declare({&hook, 1});
}

void* GetOriginalMethod(const void* detour)
{
   std::shared_lock lock(mutex);
   const auto it = method_hooks_by_detour.find(detour);
   return it != method_hooks_by_detour.end() ? it->second.original : nullptr;
}
} // namespace DInput
} // namespace Input
} // namespace Hooks
} // namespace Luma
