// The hook manager (Hooks/HookManager) when a hooked dll is unloaded: the same dll or another one comes back at its address, without a hook.
// Without a gpu. The loader's notification is passed on as DllLoader.cpp does.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <Windows.h>
#include <winternl.h>

#include "Hooks/HookManager.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"

using namespace Luma;

namespace {
using AnswerFunction = int(__cdecl*)(int);
using GetSizeFunction = DWORD(WINAPI*)(const wchar_t* path, DWORD* handle);

constexpr int FIRST_ANSWER = 100; // ReloadedDll's and OtherDll's (Run.py)
constexpr int OTHER_ANSWER = 200;

int failures = 0;
std::vector<std::string> lines;

void Check(bool passed, const std::string& what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what.c_str());
   failures += passed ? 0 : 1;
}

bool Logged(std::string_view text)
{
   return std::ranges::any_of(lines, [text](const std::string& line) { return line.contains(text); });
}

struct NotificationData
{
   ULONG flags;
   const UNICODE_STRING* full_dll_name;
   const UNICODE_STRING* base_dll_name;
   void* dll_base;
   ULONG size_of_image;
};

VOID CALLBACK OnNotification(ULONG reason, const NotificationData* data, PVOID)
{
   if (reason == 1)
      Hooks::OnModuleLoaded(std::wstring_view(data->base_dll_name->Buffer, data->base_dll_name->Length / sizeof(wchar_t)));
   else
      Hooks::OnModuleUnloaded(data->dll_base, data->size_of_image);
}

template <int Index>
struct Counted
{
   static inline AnswerFunction original = nullptr;
   static inline int calls = 0;

   static int __cdecl Detour(int value)
   {
      calls++;
      return original(value);
   }
};

GetSizeFunction original_get_size = nullptr;
int get_size_calls = 0;

DWORD WINAPI GetSize(const wchar_t* path, DWORD* handle)
{
   get_size_calls++;
   return original_get_size(path, handle);
}

template <int Index>
void Declare(HMODULE module, bool interchangeable = false)
{
   Hooks::Hook hook = {Hooks::AddressTarget{reinterpret_cast<void*>(GetProcAddress(module, "Answer")), "Answer"}, reinterpret_cast<void*>(&Counted<Index>::Detour),
      reinterpret_cast<void**>(&Counted<Index>::original)};
   hook.interchangeable = interchangeable;
   Hooks::Declare({&hook, 1});
}

// One call reaches the detour once, and the function of this dll behind it
template <int Index>
void CheckHooked(HMODULE module, int answer, const std::string& what)
{
   Counted<Index>::calls = 0;
   const int result = reinterpret_cast<AnswerFunction>(GetProcAddress(module, "Answer"))(1);
   Check(Counted<Index>::calls == 1, what + ": its call reaches the detour (" + std::to_string(Counted<Index>::calls) + " times)");
   Check(result == answer + 1, what + ": the detour's original is its function (" + std::to_string(result) + ")");
   Check(Hooks::Verify().restored == 0, what + ": no hook is reported as unhooked by someone else");
}

HMODULE Load(const wchar_t* name)
{
   HMODULE module = LoadLibraryW(name);
   if (!module)
   {
      std::printf("FAILED: the dll didn't load at its address, error %lu\n", GetLastError());
      std::exit(1);
   }
   return module;
}

void Unload(HMODULE module)
{
   FreeLibrary(module);
   MEMORY_BASIC_INFORMATION info = {};
   VirtualQuery(module, &info, sizeof(info));
   Check(info.State == MEM_FREE, "the dll is unloaded");
}
} // namespace

void Log::Write(Level, std::string_view message)
{
   lines.emplace_back(message);
}

int main()
{
   System::Modules::SetSelf(GetModuleHandleW(nullptr));
   using RegisterFunction = NTSTATUS(NTAPI*)(ULONG, decltype(&OnNotification), PVOID, PVOID*);
   void* cookie = nullptr;
   reinterpret_cast<RegisterFunction>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"))(0, &OnNotification, nullptr, &cookie);

   std::printf("The same dll again at the same address\n");
   HMODULE module = Load(L"ReloadedDll.dll");
   const HMODULE first_address = module;
   Declare<0>(module);
   CheckHooked<0>(module, FIRST_ANSWER, "first load");
   for (const char* load : {"second load", "third load"})
   {
      Unload(module);
      Check(Counted<0>::original == nullptr && Hooks::GetCounts().installed == 0, "no hook and no original is left of it");
      module = Load(L"ReloadedDll.dll");
      Check(module == first_address, "it's back at the same address");
      lines.clear();
      Declare<0>(module);
      Check(!Logged("shared with"), std::string(load) + ": hooked, not shared with the hook of the one before");
      CheckHooked<0>(module, FIRST_ANSWER, load);
   }

   std::printf("Still loaded: one of two references is gone\n");
   Load(L"ReloadedDll.dll");
   FreeLibrary(module);
   lines.clear();
   Declare<0>(module);
   Check(Logged("shared with"), "the second declaration shares the hook");
   CheckHooked<0>(module, FIRST_ANSWER, "still loaded");

   std::printf("Another dll at the address, with another detour\n");
   Unload(module);
   Check(Hooks::GetCounts().installed == 0, "the sharing hook is gone with the one it shared");
   module = Load(L"OtherDll.dll");
   Check(module == first_address, "it's at the same address");
   Declare<1>(module, true);
   CheckHooked<1>(module, OTHER_ANSWER, "another dll");
   Declare<2>(module, true);
   Check(Counted<2>::original && Counted<2>::original == Counted<1>::original, "an interchangeable detour shares its hook");
   Unload(module);
   Check(!Counted<1>::original && !Counted<2>::original, "neither has an original after the unload");

   std::printf("An original that a hook of another dll has by now\n");
   module = Load(L"OtherDll.dll");
   Declare<1>(module);
   const AnswerFunction taken = reinterpret_cast<AnswerFunction>(&GetTickCount);
   Counted<1>::original = taken;
   Unload(module);
   Check(Counted<1>::original == taken, "stays as it is");

   std::printf("An export, declared once\n");
   const Hooks::Hook get_size = Hooks::ExportHook(L"version.dll", "GetFileVersionInfoSizeW", &GetSize, original_get_size);
   Hooks::Declare({&get_size, 1});
   for (const char* load : {"first load", "second load"})
   {
      HMODULE version = LoadLibraryExW(L"version.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      get_size_calls = 0;
      const DWORD size = version ? reinterpret_cast<GetSizeFunction>(GetProcAddress(version, "GetFileVersionInfoSizeW"))(L"kernel32.dll", nullptr) : 0;
      Check(get_size_calls == 1 && size > 0, std::string(load) + ": hooked");
      Unload(version);
   }

   std::printf("Uninstalled with another dll at the address of a hook that was dropped\n");
   module = Load(L"ReloadedDll.dll");
   Declare<0>(module);
   Unload(module);
   module = Load(L"OtherDll.dll");
   const auto* code = reinterpret_cast<const unsigned char*>(GetProcAddress(module, "Answer"));
   const std::vector<unsigned char> before(code, code + 32);
   Hooks::UninstallAll(true);
   Check(std::memcmp(code, before.data(), before.size()) == 0, "its code isn't written");
   Check(reinterpret_cast<AnswerFunction>(GetProcAddress(module, "Answer"))(1) == OTHER_ANSWER + 1, "it still works");

   std::printf("%d failures\n", failures);
   return failures;
}
