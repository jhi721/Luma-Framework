// Core's DirectInput hooks (Hooks/DInput) with a fake DirectInput, version 7 and 8: a mouse the game has in exclusive mode is made non
// exclusive while the overlay is open, and given back after it.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <utility>

#define DIRECTINPUT_VERSION 0x0800
#include <Windows.h>
#include <dinput.h>

#include "Hooks/DInput/DInput7InputHooks.hpp"
#include "Hooks/DInput/DInput8InputHooks.hpp"
#include "Hooks/DInput/DInputDevices.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"

namespace {
int failures = 0;
bool overlay_open = false;
std::map<std::string, void*> detours; // By the hook's name

void Check(bool passed, const std::string& what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what.c_str());
   failures += passed ? 0 : 1;
}

// ---- DirectInput ----

struct Object
{
   void** vtable;
};

struct Device : Object
{
   void* methods[14] = {};
   DWORD level = 0;
   HWND window = nullptr;
   bool acquired = false;
   int level_changes = 0;
   int acquires = 0;
};

constexpr DWORD GAME_LEVEL = DISCL_EXCLUSIVE | DISCL_FOREGROUND;
constexpr DWORD SHARED_LEVEL = DISCL_NONEXCLUSIVE | DISCL_FOREGROUND;
const HWND WINDOW = reinterpret_cast<HWND>(uintptr_t(0x1234));
Device device;
bool foreground = true; // The game's window

HRESULT STDMETHODCALLTYPE GetProperty(Device*, REFGUID, LPDIPROPHEADER header)
{
   reinterpret_cast<DIPROPDWORD*>(header)->dwData = DIPROPAXISMODE_REL;
   return DI_OK;
}

HRESULT STDMETHODCALLTYPE Acquire(Device* self)
{
   self->acquires++;
   if (!foreground)
      return DIERR_OTHERAPPHASPRIO;
   return std::exchange(self->acquired, true) ? S_FALSE : DI_OK;
}

HRESULT STDMETHODCALLTYPE Unacquire(Device* self)
{
   return std::exchange(self->acquired, false) ? DI_OK : DI_NOEFFECT;
}

HRESULT STDMETHODCALLTYPE GetDeviceState(Device* self, DWORD size, LPVOID data)
{
   std::memset(data, 1, size);
   return self->acquired ? DI_OK : DIERR_NOTACQUIRED;
}

HRESULT STDMETHODCALLTYPE GetDeviceData(Device* self, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD)
{
   return self->acquired ? DI_OK : DIERR_NOTACQUIRED;
}

HRESULT STDMETHODCALLTYPE SetCooperativeLevel(Device* self, HWND window, DWORD flags)
{
   if (self->acquired)
      return DIERR_ACQUIRED;
   self->level = flags;
   self->window = window;
   self->level_changes++;
   return DI_OK;
}

HRESULT STDMETHODCALLTYPE CreateDevice(Object*, REFGUID, Device** out, LPUNKNOWN)
{
   device = {};
   device.vtable = device.methods;
   device.methods[5] = reinterpret_cast<void*>(&GetProperty);
   device.methods[7] = reinterpret_cast<void*>(&Acquire);
   device.methods[8] = reinterpret_cast<void*>(&Unacquire);
   device.methods[9] = reinterpret_cast<void*>(&GetDeviceState);
   device.methods[10] = reinterpret_cast<void*>(&GetDeviceData);
   device.methods[13] = reinterpret_cast<void*>(&SetCooperativeLevel);
   *out = &device;
   return DI_OK;
}

void* factory_methods[10] = {nullptr, nullptr, nullptr, reinterpret_cast<void*>(&CreateDevice)};
Object factory;

HRESULT WINAPI DirectInputCreate(HINSTANCE, DWORD, REFIID, LPVOID* out, LPUNKNOWN)
{
   *out = &factory;
   return DI_OK;
}

template <typename Function>
Function Detour(const std::string& name, Function)
{
   const auto it = detours.find(name);
   if (it == detours.end())
   {
      Check(false, name + " is hooked");
      std::exit(failures);
   }
   return reinterpret_cast<Function>(it->second);
}

// ---- Tests ----

void Test(const std::string& version, const std::string& interface_name)
{
   const auto set_level = Detour(interface_name + "::SetCooperativeLevel", &SetCooperativeLevel);
   const auto get_state = Detour(interface_name + "::GetDeviceState", &GetDeviceState);
   const auto get_data = Detour(interface_name + "::GetDeviceData", &GetDeviceData);
   const auto unacquire = Detour(interface_name + "::Unacquire", &Unacquire);
   device.methods[8] = reinterpret_cast<void*>(unacquire); // The hook is in the method's code: Luma's own calls get to it too
   DIMOUSESTATE state;
   DWORD count = 0;

   set_level(&device, WINDOW, GAME_LEVEL);
   Acquire(&device);
   Check(device.level == GAME_LEVEL && device.window == WINDOW, version + "the game's mouse is exclusive");
   get_state(&device, sizeof(state), &state);
   Check(device.level_changes == 1 && state.lX != 0, version + "nothing changes with the overlay closed");

   overlay_open = true;
   Check(get_state(&device, sizeof(state), &state) == DI_OK && state.lX == 0 && state.rgbButtons[0] == 0, version + "the game reads no input while the overlay is open");
   Check(device.level == SHARED_LEVEL && device.window == WINDOW && device.acquired, version + "the mouse is shared, and still the game's to read");
   get_state(&device, sizeof(state), &state);
   get_data(&device, sizeof(DIDEVICEOBJECTDATA), nullptr, &count, 0);
   Check(device.level_changes == 2, version + "it changes once");

   overlay_open = false;
   get_data(&device, sizeof(DIDEVICEOBJECTDATA), nullptr, &count, 0);
   Check(device.level == GAME_LEVEL && device.acquired && device.level_changes == 3, version + "the mouse is exclusive again after the overlay");

   // The overlay closes with the game in the background: DirectInput refuses the mouse until it's back
   overlay_open = true;
   get_state(&device, sizeof(state), &state);
   overlay_open = false;
   foreground = false;
   device.acquires = 0;
   for (int i = 0; i < 1000; ++i)
      get_state(&device, sizeof(state), &state);
   Check(!device.acquired && device.level == GAME_LEVEL && device.acquires >= 1 && device.acquires <= 3, version + "a refused mouse isn't asked for at each read (" + std::to_string(device.acquires) + " in 1000)");
   foreground = true;
   Sleep(120); // The time between two tries
   Check(get_state(&device, sizeof(state), &state) == DI_OK && device.acquired, version + "it's the game's again in the foreground");
   device.acquires = 0;
   Sleep(120);
   get_state(&device, sizeof(state), &state);
   Check(device.acquires == 0, version + "and isn't asked for any more");

   // The same, but the overlay opens again before the game has its mouse back
   foreground = false;
   overlay_open = true;
   get_state(&device, sizeof(state), &state);
   overlay_open = false;
   get_state(&device, sizeof(state), &state);
   foreground = true;
   Sleep(120);
   get_state(&device, sizeof(state), &state);
   Check(device.acquired && device.level == GAME_LEVEL, version + "a mouse refused twice is the game's again too");

   // The game lets a refused mouse go
   foreground = false;
   overlay_open = true;
   get_state(&device, sizeof(state), &state);
   overlay_open = false;
   get_state(&device, sizeof(state), &state);
   unacquire(&device);
   foreground = true;
   Sleep(120);
   Check(get_state(&device, sizeof(state), &state) == DIERR_NOTACQUIRED && !device.acquired, version + "a refused mouse the game let go since isn't acquired for it");
   Acquire(&device);

   // The game lets the mouse go (a menu, Alt+Tab)
   unacquire(&device);
   overlay_open = true;
   Check(get_state(&device, sizeof(state), &state) == DIERR_NOTACQUIRED && !device.acquired && device.level == SHARED_LEVEL, version + "a mouse the game let go isn't acquired for it");
   set_level(&device, WINDOW, GAME_LEVEL);
   Check(device.level == SHARED_LEVEL, version + "a level the game sets while the overlay is open waits");
   overlay_open = false;
   get_state(&device, sizeof(state), &state);
   Check(device.level == GAME_LEVEL, version + "and applies after it");

   set_level(&device, WINDOW, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
   const int changes = device.level_changes;
   overlay_open = true;
   get_state(&device, sizeof(state), &state);
   overlay_open = false;
   get_state(&device, sizeof(state), &state);
   Check(device.level == (DISCL_NONEXCLUSIVE | DISCL_BACKGROUND) && device.level_changes == changes, version + "a mouse that isn't exclusive is left alone");
}

void CreateMouse(const char* create_function, const char* create_method, REFIID iid)
{
   void* input = nullptr;
   Detour(create_function, &DirectInputCreate)(nullptr, DIRECTINPUT_VERSION, iid, &input, nullptr);
   Device* created = nullptr;
   Detour(create_method, &CreateDevice)(&factory, Luma::Hooks::Input::DInput::GUID_SYS_MOUSE, &created, nullptr);
}
} // namespace

// ---- What the hooks need of Core ----

namespace Luma {
namespace Hooks {
void Declare(std::span<const Hook> hooks)
{
   for (const Hook& hook : hooks)
   {
      const auto* method = std::get_if<AddressTarget>(&hook.target);
      const char* name = method ? method->name : std::get<ExportTarget>(hook.target).name;
      detours[name] = hook.detour;
      *hook.original = method ? method->address : reinterpret_cast<void*>(&DirectInputCreate);
   }
}

bool Scope::IsActive()
{
   return false;
}

bool Input::IsBlocking()
{
   return overlay_open;
}
} // namespace Hooks

std::string System::Modules::GetName(const void*)
{
   return {};
}

void Log::Write(Level, std::string_view) {}
} // namespace Luma

int main()
{
   constexpr GUID DIRECT_INPUT_7A = {0x9A4CB684, 0x236D, 0x11D3, {0x8E, 0x9D, 0x00, 0xC0, 0x4F, 0x68, 0x44, 0xAE}};
   constexpr GUID DIRECT_INPUT_8A = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
   Luma::Hooks::Input::DInput7::Install();
   Luma::Hooks::Input::DInput8::Install();

   factory.vtable = factory_methods;
   CreateMouse("DirectInput8Create", "IDirectInput8A::CreateDevice", DIRECT_INPUT_8A);
   Test("DirectInput 8: ", "IDirectInputDevice8A");
   CreateMouse("DirectInputCreateEx", "IDirectInput7A::CreateDevice", DIRECT_INPUT_7A);
   Test("DirectInput 7: ", "IDirectInputDevice7A");
   std::printf("%d failures\n", failures);
   return failures;
}
