#include <intrin.h>

#include "Handlers/Vulkan/VulkanMemoryHandlers.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ThirdPartyModules.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
VkResult VKAPI_CALL DetourCreateBufferView(VkDevice device, const VkBufferViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkBufferView* view)
{
   return HandleAfter<&DeviceFunctions::CreateBufferView, &Handlers::Vulkan::PostCreateBufferView>(device, info, allocator, view);
}

void VKAPI_CALL DetourDestroyBufferView(VkDevice device, VkBufferView view, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyBufferView, &Handlers::Vulkan::PreDestroyBufferView>(device, view, allocator);
}

void VKAPI_CALL DetourFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* allocator)
{
   PassToHandler<&DeviceFunctions::FreeMemory, &Handlers::Vulkan::FreeMemory>(device, memory, allocator);
}

VkResult VKAPI_CALL DetourAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory)
{
   return PassToHandler<&DeviceFunctions::AllocateMemory, &Handlers::Vulkan::AllocateMemory>(device, info, allocator, memory);
}

void VKAPI_CALL DetourDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator)
{
   PassToHandler<&DeviceFunctions::DestroyBuffer, &Handlers::Vulkan::DestroyBuffer>(device, buffer, allocator);
}

VkResult VKAPI_CALL DetourCreateBuffer(VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer)
{
   return PassToHandler<&DeviceFunctions::CreateBuffer, &Handlers::Vulkan::CreateBuffer>(device, info, allocator, buffer);
}

void VKAPI_CALL DetourGetDeviceBufferMemoryRequirements(VkDevice device, const VkDeviceBufferMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   PassToHandler<&DeviceFunctions::GetDeviceBufferMemoryRequirements, &Handlers::Vulkan::GetDeviceBufferMemoryRequirements>(device, info, requirements);
}

VkResult VKAPI_CALL DetourBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
   return PassToHandler<&DeviceFunctions::BindBufferMemory, &Handlers::Vulkan::BindBufferMemory>(device, buffer, memory, offset);
}

VkResult VKAPI_CALL DetourBindBufferMemory2(VkDevice device, uint32_t count, const VkBindBufferMemoryInfo* infos)
{
   return PassToHandler<&DeviceFunctions::BindBufferMemory2, &Handlers::Vulkan::BindBufferMemory2>(device, count, infos);
}

VkResult VKAPI_CALL DetourMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** data)
{
   const void* const caller = GetExportCaller(_ReturnAddress());
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   if (Scope::IsActive())
      return dispatch->functions.MapMemory(device, memory, offset, size, flags, data);
   return Handlers::Vulkan::MapMemory(*dispatch, device, memory, offset, size, flags, data, ThirdPartyModules::IsMiddleware(caller));
}

void VKAPI_CALL DetourUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
   const void* const caller = GetExportCaller(_ReturnAddress());
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return;
   if (!Scope::IsActive())
      Handlers::Vulkan::PreUnmapMemory(*dispatch, device, memory, ThirdPartyModules::IsMiddleware(caller));
   dispatch->functions.UnmapMemory(device, memory);
}

VkResult VKAPI_CALL DetourMapMemory2(VkDevice device, const VkMemoryMapInfoKHR* info, void** data)
{
   const void* const caller = GetExportCaller(_ReturnAddress());
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   if (Scope::IsActive())
      return dispatch->functions.MapMemory2(device, info, data);
   return Handlers::Vulkan::MapMemory2(*dispatch, device, info, data, ThirdPartyModules::IsMiddleware(caller));
}

VkResult VKAPI_CALL DetourUnmapMemory2(VkDevice device, const VkMemoryUnmapInfoKHR* info)
{
   const void* const caller = GetExportCaller(_ReturnAddress());
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   if (!Scope::IsActive())
      Handlers::Vulkan::PreUnmapMemory2(*dispatch, device, info, ThirdPartyModules::IsMiddleware(caller));
   return dispatch->functions.UnmapMemory2(device, info);
}

VkResult VKAPI_CALL DetourFlushMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges)
{
   return HandleBefore<&DeviceFunctions::FlushMappedMemoryRanges, &Handlers::Vulkan::PreFlushMappedMemoryRanges>(device, count, ranges);
}

VkResult VKAPI_CALL DetourInvalidateMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges)
{
   return HandleBefore<&DeviceFunctions::InvalidateMappedMemoryRanges, &Handlers::Vulkan::PreInvalidateMappedMemoryRanges>(device, count, ranges);
}

VkDeviceAddress VKAPI_CALL DetourGetBufferDeviceAddress(VkDevice device, const VkBufferDeviceAddressInfo* info)
{
   return PassToHandler<&DeviceFunctions::GetBufferDeviceAddress, &Handlers::Vulkan::GetBufferDeviceAddress>(device, info);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
