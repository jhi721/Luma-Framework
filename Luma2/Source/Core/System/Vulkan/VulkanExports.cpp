#include <Windows.h>

#include <delayimp.h>

#include <atomic>
#include <string_view>
#include <vector>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include "DllLoader.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"

// VulkanExports.def has the exports that only pass the call on. They are the linker's stubs of delay-loaded imports: the first call goes to ResolveStub, later ones are a
// jump to the system's vulkan-1.dll. The arguments and the return address stay the game's, which a C++ function or Wine, that can't open a forwarder's full path, wouldn't allow.
// The functions below return an error when there is no Vulkan. On 32 bit they are decorated ("_Name@ArgumentsSize"), and GetProcAddress of the plain name (DXVK's) would find nothing.
#ifdef _WIN64
#define LUMA_VULKAN_FUNCTION(name, arguments_size) __pragma(comment(linker, "/EXPORT:" #name))
#else
#define LUMA_VULKAN_FUNCTION(name, arguments_size) __pragma(comment(linker, "/EXPORT:" #name "=_" #name "@" #arguments_size))
#endif

LUMA_VULKAN_FUNCTION(vkCreateDevice, 16)
LUMA_VULKAN_FUNCTION(vkCreateInstance, 12)
LUMA_VULKAN_FUNCTION(vkGetDeviceProcAddr, 8)
LUMA_VULKAN_FUNCTION(vkGetInstanceProcAddr, 8)

namespace {
constexpr std::string_view STUBS_DLL = "vulkan-1.dll"; // As the import library names it
constexpr const wchar_t* VULKAN_DLL = L"vulkan-1.dll";

// The functions below look theirs up until it's found. Several threads can do it for the same function, and store the same address.
template <typename Function>
Function FindFunction(std::atomic<Function>* found, const char* name)
{
   Function function = *found;
   if (!function)
   {
      function = reinterpret_cast<Function>(Luma::System::Modules::LoadSystemExport(VULKAN_DLL, name));
      if (function)
         *found = function;
   }
   return function;
}

// The names of VulkanExports.def, from the table that the linker made for its helper
std::vector<const char*> GetStubs()
{
   const auto* base = reinterpret_cast<const uint8_t*>(Luma::System::Modules::GetSelf());
   const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
   const auto* imports = reinterpret_cast<const ImgDelayDescr*>(base + nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress);
   while (reinterpret_cast<const char*>(base + imports->rvaDLLName) != STUBS_DLL)
      imports++;
   std::vector<const char*> stubs;
   for (const auto* name = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + imports->rvaINT); name->u1.AddressOfData; name++)
      stubs.push_back(reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData)->Name);
   return stubs;
}

// A game can ask GetProcAddress which functions there are, so it must not find the stub of one that the system's dll doesn't have. Runs under the loader lock.
void RemoveMissingStubs()
{
   namespace Modules = Luma::System::Modules;
   std::vector<const char*> missing = GetStubs();
   // This only maps the file and runs none of its code. If the dll is already loaded we get that one, which can be Luma itself with a "<game>.exe.local".
   const HMODULE system = LoadLibraryExW(Modules::GetSystemPath(VULKAN_DLL).c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
   if (system)
   {
      const auto image = reinterpret_cast<HMODULE>(uintptr_t(system) & ~uintptr_t(3)); // The low bits tell how it's mapped
      const bool is_vulkan = image != Modules::GetSelf() && Modules::HasExport(image, "vkGetInstanceProcAddr");
      if (is_vulkan)
         std::erase_if(missing, [image](const char* name) { return Modules::HasExport(image, name); });
      FreeLibrary(system);
      if (!is_vulkan)
      {
         Luma::Log::Error("Core: the system's vulkan-1.dll is Luma itself or has no Vulkan, the game can find functions that don't work");
         return;
      }
   }
   else if (const DWORD error = GetLastError(); error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND && error != ERROR_MOD_NOT_FOUND)
   {
      Luma::Log::Error("Core: the system's vulkan-1.dll can't be read, error {}, the game can find functions that don't work", error);
      return;
   }
   if (!Modules::RemoveExports(Modules::GetSelf(), missing))
      Luma::Log::Error("Core: Luma's exports can't be changed, the game can find functions that the system's vulkan-1.dll doesn't have");
   else if (!missing.empty())
      Luma::Log::Info("Core: {} functions aren't exported: {}", missing.size(), system ? "the system's vulkan-1.dll doesn't have them" : "the system has no vulkan-1.dll");
}

[[maybe_unused]] const bool IS_PREPARE_SET = (Luma::Loader::SetPrepareExports(&RemoveMissingStubs), true);

// The hook of the linker's helper, which loads another delay-loaded dll itself
FARPROC WINAPI ResolveStub(unsigned int notification, DelayLoadInfo* info)
{
   if (notification != dliStartProcessing || info->szDll != STUBS_DLL)
      return nullptr;
   const auto function = reinterpret_cast<FARPROC>(Luma::System::Modules::LoadSystemExport(VULKAN_DLL, info->dlp.szProcName));
   if (!function)
   {
      // GetProcAddress doesn't find it (RemoveMissingStubs), but a game that imports it got the stub before that. We can't return an error: the stub knows neither the function's
      // result nor, on 32 bit, the size of its arguments. Without the exception the helper would go on with Luma's own dll.
      Luma::Log::Error("Core: {} isn't in the system's vulkan-1.dll, and the game called it", info->dlp.szProcName);
      RaiseException(VcppException(ERROR_SEVERITY_ERROR, ERROR_PROC_NOT_FOUND), EXCEPTION_NONCONTINUABLE, 0, nullptr);
   }
   *info->ppfn = function;
   return function;
}
} // namespace

extern "C" const PfnDliHook __pfnDliNotifyHook2 = &ResolveStub;

extern "C"
{
   PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* name)
   {
      static constinit std::atomic<PFN_vkGetInstanceProcAddr> found = nullptr;
      const auto function = FindFunction(&found, "vkGetInstanceProcAddr");
      return function ? function(instance, name) : nullptr;
   }

   PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* name)
   {
      static constinit std::atomic<PFN_vkGetDeviceProcAddr> found = nullptr;
      const auto function = FindFunction(&found, "vkGetDeviceProcAddr");
      return function ? function(device, name) : nullptr;
   }

   VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* create_info, const VkAllocationCallbacks* allocator, VkInstance* instance)
   {
      static constinit std::atomic<PFN_vkCreateInstance> found = nullptr;
      const auto function = FindFunction(&found, "vkCreateInstance");
      return function ? function(create_info, allocator, instance) : VK_ERROR_INITIALIZATION_FAILED;
   }

   VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo* create_info, const VkAllocationCallbacks* allocator, VkDevice* device)
   {
      static constinit std::atomic<PFN_vkCreateDevice> found = nullptr;
      const auto function = FindFunction(&found, "vkCreateDevice");
      return function ? function(physical_device, create_info, allocator, device) : VK_ERROR_INITIALIZATION_FAILED;
   }
}
