#pragma once

#include <intrin.h>

#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
constexpr const wchar_t* MODULE = L"vulkan-1.dll";

// Luma is in the loader's chain: it gets the exports' calls from there
bool IsLayer();

// From here on calls of the exports are asked whether an SDK makes them (Scope::AddIgnoredModule): frame generation's, whose swapchain is below
// Luma's and calls the driver's from its own threads
void WatchProviderCalls();
bool IsProviderCall(const void* caller);

// A detour of a function the game imports from the loader (DOOM), instead of asking vk*ProcAddr for it. Every process call passes there: Luma's
// own, the loader's (its vkGetDeviceProcAddr returns some of the exports) and those of devices Luma doesn't know go on to the export.
template <auto Detour, typename Function = decltype(Detour)>
struct ExportDetour;

// Whether the detour asks who calls it (GetExportCaller)
template <auto Detour>
inline constexpr bool NEEDS_CALLER = false;
// While such a detour runs for an export
inline thread_local const void* export_caller = nullptr;

// The caller of a detour with NEEDS_CALLER, whose return address is Luma's when the call came through the export
inline const void* GetExportCaller(const void* return_address)
{
   return export_caller ? export_caller : return_address;
}

template <auto Detour, typename Return, typename Handle, typename... Arguments>
struct ExportDetour<Detour, Return(VKAPI_PTR*)(Handle, Arguments...)>
{
   static inline Return(VKAPI_PTR* original)(Handle, Arguments...) = nullptr;

   static Return VKAPI_CALL Call(Handle handle, Arguments... arguments)
   {
      if (IsLayer() || Scope::IsActive() || IsProviderCall(_ReturnAddress()) || !FindDeviceCached(handle))
         return original(handle, arguments...);
      if constexpr (NEEDS_CALLER<Detour>)
      {
         struct Reset
         {
            ~Reset() { export_caller = nullptr; }
         } reset;

         export_caller = _ReturnAddress();
         return Detour(handle, arguments...);
      }
      else
      {
         return Detour(handle, arguments...);
      }
   }
};

template <auto Detour>
Hook DeviceExportHook(const char* name)
{
   Hook hook = ExportHook(MODULE, name, &ExportDetour<Detour>::Call, ExportDetour<Detour>::original);
   hook.optional = true; // The loader has the functions of its own Vulkan version
   return hook;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
