#include <intrin.h>

#include "Hooks/ThirdPartyModules.hpp"
#include "Handlers/Vulkan/VulkanMemoryHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanUnmovedDetours.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#include "Trace/Vulkan/VulkanTransfers.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
// Luma writes behind the game's descriptor heaps through its mappings, which may end with them. Not for one placed in reserved addresses.
VkDeviceSize GetSizeToMap(const Context& context, VkDeviceSize size, VkMemoryMapFlags flags)
{
   return context.from_game && context.followed && flags == 0 && HeapTail::HasTails(*context.dispatch) ? VK_WHOLE_SIZE : size;
}

// Whether the game's events are told of a mapping: middleware's aren't its, as on D3D12
bool TellsMapping(const Context& context, const void* caller)
{
   return context.from_game && !ThirdPartyModules::IsMiddleware(GetExportCaller(caller));
}
} // namespace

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
   LUMA_CONTEXT(device)
   if (memory != VK_NULL_HANDLE)
      LUMA_EVENT(FreeMemory, device, memory, allocator)
   if (context.followed && memory != VK_NULL_HANDLE)
   {
      Vk::UnmapMemory(*context->objects, memory);
      if (context->objects->uploads)
         context->objects->uploads->RemoveMemory(memory);
   }
   if (context.from_game && !Live::FinishCopies(*context.dispatch))
      return;
#if DEVELOPMENT
   if (context.from_game)
      Trace::Stats::Vulkan::RecordFree(device, memory);
#endif
   LUMA_TIME(FreeMemory, context->functions.FreeMemory(device, memory, allocator));
}

VkResult VKAPI_CALL DetourAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
#if DEVELOPMENT
   if (context.from_game)
   {
      const int64_t start = Trace::Stats::Vulkan::GetTicks();
      const VkResult result = context->functions.AllocateMemory(device, info, allocator, memory);
      if (result == VK_SUCCESS)
         Trace::Stats::Vulkan::RecordAllocation(device, *info, *memory, start);
      return result;
   }
#endif
   return context->functions.AllocateMemory(device, info, allocator, memory);
}

void VKAPI_CALL DetourDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (buffer != VK_NULL_HANDLE)
      LUMA_EVENT(DestroyBuffer, device, buffer, allocator)
   if (context.followed && buffer != VK_NULL_HANDLE)
      Vk::RemoveBuffer(*context->objects, buffer);
   LUMA_TIME(DestroyBuffer, context->functions.DestroyBuffer(device, buffer, allocator));
}

VkResult VKAPI_CALL DetourCreateBuffer(VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.CreateBuffer(device, info, allocator, buffer);
   VkBufferCreateInfo edited = *info;
   Notify(&GameEvents::on_create_buffer, device, edited);
   const auto create = [&] {
      const Readbacks::BufferRequest request(edited);
      const VkBufferCreateInfo& used = context.followed ? request.Get() : edited;
      VkBufferCreateInfo larger = used;
      larger.size += context.followed ? HeapTail::GetSize(*context.dispatch, used) : 0;
      bool is_larger = larger.size != used.size;
      VkResult result = LUMA_TIME(CreateBuffer, context->functions.CreateBuffer(device, &larger, allocator, buffer));
      if (result != VK_SUCCESS && is_larger)
      {
         HeapTail::OnRefused(result);
         is_larger = false;
         result = LUMA_TIME(CreateBuffer, context->functions.CreateBuffer(device, &used, allocator, buffer));
      }
      if (result == VK_SUCCESS)
      {
         LUMA_FOLLOW(Vk::AddBuffer(*context->objects, *buffer, used, HeapTail::MakeTail(*context.dispatch, used, is_larger)))
      }
      return result;
   };
   VkResult result = create();
   if (result != VK_SUCCESS && Game::Registry::GetVulkanEvents().on_create_buffer)
   {
      edited = *info;
      result = create();
   }
   if (result != VK_SUCCESS)
      return result;
   Notify(&GameEvents::on_init_buffer, device, edited, *buffer);
   return result;
}

void VKAPI_CALL DetourGetDeviceBufferMemoryRequirements(VkDevice device, const VkDeviceBufferMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   LUMA_CONTEXT(device)
   if (!context.from_game)
      return context->functions.GetDeviceBufferMemoryRequirements(device, info, requirements);
   // Those of the buffer Luma will make of it
   VkBufferCreateInfo edited = *info->pCreateInfo;
   Notify(&GameEvents::on_create_buffer, device, edited);
   const Readbacks::BufferRequest request(edited);
   VkBufferCreateInfo larger = context.followed ? request.Get() : edited;
   larger.size += context.followed ? HeapTail::GetSize(*context.dispatch, larger) : 0;
   VkDeviceBufferMemoryRequirements changed = *info;
   changed.pCreateInfo = &larger;
   context->functions.GetDeviceBufferMemoryRequirements(device, &changed, requirements);
}

VkResult VKAPI_CALL DetourBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (context.followed)
      Vk::BindBuffer(*context->objects, buffer, memory, offset);
   const VkResult result = context->functions.BindBufferMemory(device, buffer, memory, offset);
   if (result == VK_SUCCESS && context.from_game)
      Notify(&GameEvents::on_bind_buffer_memory, device, buffer, memory, offset);
   return result;
}

VkResult VKAPI_CALL DetourBindBufferMemory2(VkDevice device, uint32_t count, const VkBindBufferMemoryInfo* infos)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   for (uint32_t i = 0; context.followed && i < count; i++)
      Vk::BindBuffer(*context->objects, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
   const VkResult result = context->functions.BindBufferMemory2(device, count, infos);
   for (uint32_t i = 0; result == VK_SUCCESS && context.from_game && i < count; i++)
      Notify(&GameEvents::on_bind_buffer_memory, device, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
   return result;
}

VkResult VKAPI_CALL DetourMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** data)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   VkDeviceSize mapped = GetSizeToMap(context, size, flags);
   VkResult result = context->functions.MapMemory(device, memory, offset, mapped, flags, data);
   if (result != VK_SUCCESS && mapped != size)
      result = context->functions.MapMemory(device, memory, offset, mapped = size, flags, data);
   if (result == VK_SUCCESS && context.followed)
   {
      Vk::MapMemory(*context->objects, memory, offset, mapped, *data);
      LUMA_TRACE(Trace::Vulkan::RecordMemoryAccess(*context.dispatch, "vkMapMemory", memory, offset, size);)
   }
   if (result == VK_SUCCESS && TellsMapping(context, _ReturnAddress()))
      Notify(&GameEvents::on_map, device, memory, offset, size, *data);
   return result;
}

void VKAPI_CALL DetourUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
   const void* const caller = GetExportCaller(_ReturnAddress());
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return;
   if (!Scope::IsActive())
      Handlers::Vulkan::PreUnmapMemory(*dispatch, device, memory, caller);
   dispatch->functions.UnmapMemory(device, memory);
}

VkResult VKAPI_CALL DetourMapMemory2(VkDevice device, const VkMemoryMapInfoKHR* info, void** data)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   VkMemoryMapInfoKHR mapped = *info;
   mapped.size = GetSizeToMap(context, info->size, info->flags);
   VkResult result = context->functions.MapMemory2(device, &mapped, data);
   if (result != VK_SUCCESS && mapped.size != info->size)
   {
      mapped.size = info->size;
      result = context->functions.MapMemory2(device, &mapped, data);
   }
   if (result == VK_SUCCESS && context.followed)
   {
      Vk::MapMemory(*context->objects, info->memory, info->offset, mapped.size, *data);
      LUMA_TRACE(Trace::Vulkan::RecordMemoryAccess(*context.dispatch, "vkMapMemory2", info->memory, info->offset, info->size);)
   }
   if (result == VK_SUCCESS && TellsMapping(context, _ReturnAddress()))
      Notify(&GameEvents::on_map, device, info->memory, info->offset, info->size, *data);
   return result;
}

VkResult VKAPI_CALL DetourUnmapMemory2(VkDevice device, const VkMemoryUnmapInfoKHR* info)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (TellsMapping(context, _ReturnAddress()))
      Notify(&GameEvents::on_unmap, device, info->memory);
   // Reserved memory (VK_EXT_map_memory_placed) isn't the game's to read either
   if (context.followed)
   {
      LUMA_TRACE(Trace::Vulkan::RecordUnmap(*context.dispatch, "vkUnmapMemory2", info->memory);)
      Vk::UnmapMemory(*context->objects, info->memory);
   }
   return context->functions.UnmapMemory2(device, info);
}

VkResult VKAPI_CALL DetourFlushMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   LUMA_TRACE(for (uint32_t i = 0; context.followed && i < count; i++)
         Trace::Vulkan::RecordMemoryAccess(*context.dispatch, "vkFlushMappedMemoryRanges", ranges[i].memory, ranges[i].offset, ranges[i].size);)
   return context->functions.FlushMappedMemoryRanges(device, count, ranges);
}

VkResult VKAPI_CALL DetourInvalidateMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   LUMA_TRACE(for (uint32_t i = 0; context.followed && i < count; i++)
         Trace::Vulkan::RecordMemoryAccess(*context.dispatch, "vkInvalidateMappedMemoryRanges", ranges[i].memory, ranges[i].offset, ranges[i].size, true);)
   return context->functions.InvalidateMappedMemoryRanges(device, count, ranges);
}

VkDeviceAddress VKAPI_CALL DetourGetBufferDeviceAddress(VkDevice device, const VkBufferDeviceAddressInfo* info)
{
   LUMA_CONTEXT(device, 0)
   const VkDeviceAddress address = context->functions.GetBufferDeviceAddress(device, info);
   if (context.followed)
      Vk::AddBufferAddress(*context->objects, info->buffer, address);
   return address;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
