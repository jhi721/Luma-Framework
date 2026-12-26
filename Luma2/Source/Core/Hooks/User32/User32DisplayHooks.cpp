#include "Hooks/User32/User32DisplayHooks.hpp"

#include <Windows.h>
#include <intrin.h>

#include <atomic>

#include "Display/Swapchain.hpp"
#include "Display/Vulkan/VulkanSurface.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Hooks {
namespace DisplaySettings {
namespace User32 {
namespace {
decltype(&::ChangeDisplaySettingsA) original_change_a = nullptr;
decltype(&::ChangeDisplaySettingsW) original_change_w = nullptr;
decltype(&::ChangeDisplaySettingsExA) original_change_ex_a = nullptr;
decltype(&::ChangeDisplaySettingsExW) original_change_ex_w = nullptr;

std::atomic<bool> mode_kept = false;

BOOL GetCurrentMode(const char* device, DEVMODEA& mode)
{
   return EnumDisplaySettingsA(device, ENUM_CURRENT_SETTINGS, &mode);
}

BOOL GetCurrentMode(const wchar_t* device, DEVMODEW& mode)
{
   return EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &mode);
}

// Whether the game is only told that its call worked. The functions can call each other, which gets the same answer; no scope of Luma's around them,
// as they send WM_DISPLAYCHANGE to the game's window.
template <typename Char, typename Mode>
bool KeepsMode(const Char* device, const Mode* mode, DWORD flags, const void* caller)
{
   // A game of DXGI's too changes it before its first device
   if (Scope::IsActive() || Scope::IsIgnoredCaller(caller) || (Display::Swapchain::UsesDxgi() && GetVulkanDeviceCount() == 0))
      return false;
   Mode current = {.dmSize = sizeof(Mode)};
   if (!mode || !Display::Swapchain::IsBorderless() || !GetCurrentMode(device, current) || !Display::Swapchain::Vulkan::IsFullscreenMode(*mode, current, flags))
   {
      if (!(flags & CDS_TEST))
         mode_kept = false; // Back to the desktop's, which is still there
      return false;
   }
   if (!mode_kept.exchange(true))
      Log::Info("Swapchain: the game asks for the display mode {}x{} at {} Hz, borderless keeps {}x{} at {} Hz", mode->dmPelsWidth, mode->dmPelsHeight, mode->dmDisplayFrequency,
         current.dmPelsWidth, current.dmPelsHeight, current.dmDisplayFrequency);
   return true;
}

LONG WINAPI ChangeDisplaySettingsA(DEVMODEA* mode, DWORD flags)
{
   if (KeepsMode<char>(nullptr, mode, flags, _ReturnAddress()))
      return DISP_CHANGE_SUCCESSFUL;
   return original_change_a(mode, flags);
}

LONG WINAPI ChangeDisplaySettingsW(DEVMODEW* mode, DWORD flags)
{
   if (KeepsMode<wchar_t>(nullptr, mode, flags, _ReturnAddress()))
      return DISP_CHANGE_SUCCESSFUL;
   return original_change_w(mode, flags);
}

LONG WINAPI ChangeDisplaySettingsExA(LPCSTR device, DEVMODEA* mode, HWND window, DWORD flags, void* parameter)
{
   if (KeepsMode(device, mode, flags, _ReturnAddress()))
      return DISP_CHANGE_SUCCESSFUL;
   return original_change_ex_a(device, mode, window, flags, parameter);
}

LONG WINAPI ChangeDisplaySettingsExW(LPCWSTR device, DEVMODEW* mode, HWND window, DWORD flags, void* parameter)
{
   if (KeepsMode(device, mode, flags, _ReturnAddress()))
      return DISP_CHANGE_SUCCESSFUL;
   return original_change_ex_w(device, mode, window, flags, parameter);
}
} // namespace

void Install()
{
   const Hook hooks[] = {
      ExportHook(L"user32.dll", "ChangeDisplaySettingsA", &ChangeDisplaySettingsA, original_change_a),
      ExportHook(L"user32.dll", "ChangeDisplaySettingsW", &ChangeDisplaySettingsW, original_change_w),
      ExportHook(L"user32.dll", "ChangeDisplaySettingsExA", &ChangeDisplaySettingsExA, original_change_ex_a),
      ExportHook(L"user32.dll", "ChangeDisplaySettingsExW", &ChangeDisplaySettingsExW, original_change_ex_w),
   };
   Declare(hooks);
}

bool IsModeKept()
{
   return mode_kept.load(std::memory_order_relaxed);
}
} // namespace User32
} // namespace DisplaySettings
} // namespace Hooks
} // namespace Luma
