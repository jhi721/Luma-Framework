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

// From here on an SDK's calls of the exports are told apart: frame generation's swapchain is below Luma's
void WatchProviderCalls();
bool IsProviderCall(const void* caller);

// For a game that imports the function (DOOM). Passes on calls of Luma, the loader and devices Luma doesn't know.
template <auto Detour, typename Function = decltype(Detour)>
struct ExportDetour;

template <auto Detour>
inline constexpr bool NEEDS_CALLER = false;
// While a detour with NEEDS_CALLER runs for an export
inline thread_local const void* export_caller = nullptr;

// The caller of a detour with NEEDS_CALLER. `return_address` is Luma's when the call came through the export.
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
