#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include <Windows.h>

#include "Hooks/InputHooks.hpp"

namespace Luma {
namespace Hooks {
namespace Input {
namespace DInput {
// From dinput.h, defined here so neither "dinput8.lib" nor "dxguid.lib" is linked
constexpr GUID GUID_SYS_MOUSE = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr GUID GUID_SYS_KEYBOARD = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

// Only the mouse and keyboard are blocked
enum class DeviceKind : uint8_t
{
   Other,
   Mouse,
   Keyboard,
};

// `Other` forgets the device: an address can be reused
void SetDeviceKind(const void* device, DeviceKind kind);
DeviceKind GetDeviceKind(const void* device);

// Each detour is hooked once, at the method code of the first object it's given, and always calls that hook's original. A later object
// whose slot holds other code (another tool patched the shared vtable, or another copy of the dll) isn't hooked again: that code
// usually calls the hooked one.
void HookMethod(const void* object, size_t index, void* detour, const char* name);
// The original of the method `detour` is hooked at, null if it isn't hooked
void* GetOriginalMethod(const void* detour);

template <typename Function>
Function GetOriginal(Function detour)
{
   return reinterpret_cast<Function>(GetOriginalMethod(reinterpret_cast<const void*>(detour)));
}

// How a device shares its input with Windows and the other programs. A mouse a game has in exclusive mode (DOOM 2016 in play) moves no
// cursor and sends no mouse messages: the overlay gets them by making it non exclusive while it's open.
struct CooperativeLevel
{
   HWND window = nullptr;
   DWORD flags = 0;
};

// The game's level for a device, and what to give DirectInput instead of it now
CooperativeLevel SetGameLevel(const void* device, CooperativeLevel level, bool overlay_has_input, uint32_t version);
// The level to change a mouse to since the overlay opened or closed, once per change
std::optional<CooperativeLevel> TakeLevelChange(const void* device, bool overlay_has_input);

// The game had the device acquired before Luma changed its level. Acquire fails while its window isn't in the foreground.
void SetPendingAcquire(const void* device, bool pending);
// Whether to try it now: not at each read, a game can poll a device thousands of times per second
bool TakeAcquireTry(const void* device);

// In every version of the interface
constexpr size_t UNACQUIRE_INDEX = 8;
constexpr size_t SET_COOPERATIVE_LEVEL_INDEX = 13;

// `VERSION`: DirectInput's. It also keeps the linker from folding two versions' detours into one, which is only hooked once.
template <typename Device, uint32_t VERSION>
HRESULT STDMETHODCALLTYPE SetCooperativeLevel(Device* device, HWND window, DWORD flags)
{
   const auto original = GetOriginal(&SetCooperativeLevel<Device, VERSION>);
   if (!original)
      return E_FAIL;
   const CooperativeLevel level = SetGameLevel(device, {window, flags}, IsBlocking(), VERSION);
   return original(device, level.window, level.flags);
}

// A device the game let go itself isn't acquired for it
template <typename Device, uint32_t VERSION>
HRESULT STDMETHODCALLTYPE Unacquire(Device* device)
{
   const auto original = GetOriginal(&Unacquire<Device, VERSION>);
   if (!original)
      return MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, VERSION); // Without a use of VERSION the linker folds the versions, see above
   SetPendingAcquire(device, false);
   return original(device);
}

// Called where the game reads the device, on the thread it uses it from
template <uint32_t VERSION, typename Device>
void UpdateLevel(Device* device)
{
   const std::optional<CooperativeLevel> level = TakeLevelChange(device, IsBlocking());
   if (const auto original = level ? GetOriginal(&SetCooperativeLevel<Device, VERSION>) : nullptr)
   {
      // The level can't change while the device is acquired. DI_OK: it was.
      const auto unacquire = GetOriginal(&Unacquire<Device, VERSION>);
      if ((unacquire ? unacquire(device) : device->Unacquire()) == S_OK)
         SetPendingAcquire(device, true);
      original(device, level->window, level->flags); // Only fails without the game's window
   }
   if (TakeAcquireTry(device) && SUCCEEDED(device->Acquire()))
      SetPendingAcquire(device, false);
}
} // namespace DInput
} // namespace Input
} // namespace Hooks
} // namespace Luma
