// A game that imports Vulkan's functions: it has the stubs, also those that GetProcAddress doesn't find. VulkanExportsTest starts it, with the folder of the fake to go on with.

#include <string>

#include <Windows.h>

#include <delayimp.h>

#include "Checks.hpp"

extern "C"
{
   __declspec(dllimport) const char* vkAllocateMemory(const void** caller);
   __declspec(dllimport) const char* vkUnmapMemory2(const void** caller); // Run.py's MISSING
}

namespace {
constexpr DWORD NOT_FOUND = VcppException(ERROR_SEVERITY_ERROR, ERROR_PROC_NOT_FOUND);

// 0 without an exception
DWORD Call(const char* (*function)(const void**))
{
   __try
   {
      const void* caller = nullptr;
      function(&caller);
      return 0;
   }
   __except (EXCEPTION_EXECUTE_HANDLER)
   {
      return GetExceptionCode();
   }
}

void CheckMissing(const char* (*function)(const void**), const std::string& name)
{
   Check(Call(function) == NOT_FOUND && Call(function) == NOT_FOUND, name + " raises an exception, at each call");
   Check(GetLog().contains(name), "the log names it: " + GetLog());
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
   if (argc != 3)
      return 1;
   EndIfStuck();
   if (std::wstring(argv[1]) == L"nothing")
   {
      CheckMissing(vkAllocateMemory, "vkAllocateMemory");
      SetSystem(argv[2]);
   }
   Check(Call(vkAllocateMemory) == 0, "a function that the system's dll has is called");
   CheckMissing(vkUnmapMemory2, "vkUnmapMemory2");
   return failures;
}
