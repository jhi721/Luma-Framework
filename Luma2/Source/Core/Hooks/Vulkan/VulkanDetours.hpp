#pragma once

#include <type_traits>

#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

// What VulkanFeatureHooks.cpp hooks. The detours are in the Vulkan*Hooks.cpp files, by area: they find the device and pass on what isn't the
// game's call, the functions of Handlers/Vulkan do the rest.

namespace Luma {
namespace Hooks {
namespace Vulkan {
#define LUMA_DECLARE_DETOUR(group, name) std::remove_pointer_t<PFN_vk##name> Detour##name;
LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_DECLARE_DETOUR)
#undef LUMA_DECLARE_DETOUR

// Of a call whose device Luma didn't see created, which can't be passed on
template <typename Return>
Return GetLostResult()
{
   if constexpr (std::is_same_v<Return, VkResult>)
      return VK_ERROR_DEVICE_LOST;
   else
      return Return();
}

// The three below are a detour's body. FUNCTION is the member of DeviceFunctions and HANDLER gets the dispatch, then the arguments, which it can
// take by reference to change them. Luma's own calls and the libraries' only go to the driver. They don't enter a scope, unlike D3D's Detours::Report: a handler
// opens a Scope::Guard itself around what isn't the game's.

// The handler calls the driver
template <auto FUNCTION, auto HANDLER, typename Handle, typename... Arguments>
auto PassToHandler(Handle handle, Arguments... arguments)
{
   using Return = decltype((DeviceFunctions().*FUNCTION)(handle, arguments...));
   const DeviceDispatch* const dispatch = FindDeviceCached(handle);
   if (!dispatch)
      return GetLostResult<Return>();
   if (Scope::IsActive())
      return (dispatch->functions.*FUNCTION)(handle, arguments...);
   return HANDLER(*dispatch, handle, arguments...);
}

// The handler comes before the driver. One that returns a bool keeps the call from it with true.
template <auto FUNCTION, auto HANDLER, typename Handle, typename... Arguments>
auto HandleBefore(Handle handle, Arguments... arguments)
{
   using Return = decltype((DeviceFunctions().*FUNCTION)(handle, arguments...));
   const DeviceDispatch* const dispatch = FindDeviceCached(handle);
   if (!dispatch)
      return GetLostResult<Return>();
   if (!Scope::IsActive())
   {
      if constexpr (std::is_same_v<decltype(HANDLER(*dispatch, handle, arguments...)), bool>)
      {
         static_assert(std::is_void_v<Return>, "A handler that keeps a call with a result from the driver returns the result itself: PassToHandler");
         if (HANDLER(*dispatch, handle, arguments...))
            return;
      }
      else
         HANDLER(*dispatch, handle, arguments...);
   }
   return (dispatch->functions.*FUNCTION)(handle, arguments...);
}

// The handler comes after the driver, if that did what it was asked to
template <auto FUNCTION, auto HANDLER, typename Handle, typename... Arguments>
auto HandleAfter(Handle handle, Arguments... arguments)
{
   using Return = decltype((DeviceFunctions().*FUNCTION)(handle, arguments...));
   const DeviceDispatch* const dispatch = FindDeviceCached(handle);
   if (!dispatch)
      return GetLostResult<Return>();
   const bool from_game = !Scope::IsActive();
   if constexpr (std::is_void_v<Return>)
   {
      (dispatch->functions.*FUNCTION)(handle, arguments...);
      if (from_game)
         HANDLER(*dispatch, handle, arguments...);
   }
   else
   {
      static_assert(std::is_same_v<Return, VkResult>);
      const VkResult result = (dispatch->functions.*FUNCTION)(handle, arguments...);
      if (result == VK_SUCCESS && from_game)
         HANDLER(*dispatch, handle, arguments...);
      return result;
   }
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
