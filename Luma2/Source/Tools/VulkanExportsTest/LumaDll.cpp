// What VulkanExports.cpp needs of Luma. Run.py compiles the dll with GetTestDirectoryW as its GetSystemDirectoryW: the system's vulkan-1.dll is a fake.

#undef GetSystemDirectoryW
#include <Windows.h>

#include "DllLoader.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"

extern "C" UINT WINAPI GetTestDirectoryW(LPWSTR path, UINT size)
{
   return GetEnvironmentVariableW(L"LUMA_TEST_SYSTEM", path, size);
}

void Luma::Log::Write(Level, std::string_view message)
{
   SetEnvironmentVariableA("LUMA_TEST_LOG", std::string(message).c_str());
}

namespace {
constinit void (*prepare_exports)() = nullptr;
}

void Luma::Loader::SetPrepareExports(void (*prepare)())
{
   prepare_exports = prepare;
}

// Of a delay-loaded dll that isn't Vulkan's
extern "C" __declspec(dllexport) DWORD LumaTestGetVersionSize()
{
   return GetFileVersionInfoSizeW(L"kernel32.dll", nullptr);
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, void*)
{
   if (reason == DLL_PROCESS_ATTACH)
   {
      Luma::System::Modules::SetSelf(module);
      prepare_exports();
   }
   return TRUE;
}
