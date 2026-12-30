#include "Handlers/Vulkan/VulkanMemoryHandlers.hpp"

#include <optional>

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Hooks/Vulkan/VulkanAddressExtension.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanTransfers.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace HeapTail = Resources::HeapTail::Vulkan;
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace Readbacks = Resources::CBufferReadback::Vulkan;
namespace Stats = Trace::Stats::Vulkan;

namespace {
// Luma writes behind the game's descriptor heaps, where its mappings may end. Not for one placed in reserved addresses.
VkDeviceSize GetSizeToMap(const DeviceDispatch& dispatch, VkDeviceSize size, VkMemoryMapFlags flags)
{
   return dispatch.objects && flags == 0 && HeapTail::HasTails(dispatch) ? VK_WHOLE_SIZE : size;
}

void OnUnmap(const DeviceDispatch& dispatch, VkDevice device, VkDeviceMemory memory, [[maybe_unused]] const char* function, bool is_middleware)
{
   if (!is_middleware)
      Notify(&GameEvents::on_unmap, device, memory);
   if (!dispatch.objects)
      return;
#if DEVELOPMENT
   Trace::Vulkan::RecordUnmap(dispatch, function, memory);
#endif
   Vk::UnmapMemory(*dispatch.objects, memory);
}
} // namespace

void PostCreateBufferView(const DeviceDispatch& dispatch, VkDevice, const VkBufferViewCreateInfo* info, const VkAllocationCallbacks*, VkBufferView* view)
{
   if (dispatch.objects)
      Vk::AddBufferView(*dispatch.objects, *view, *info);
}

void PreDestroyBufferView(const DeviceDispatch& dispatch, VkDevice, VkBufferView view, const VkAllocationCallbacks*)
{
   if (dispatch.objects && view != VK_NULL_HANDLE)
      dispatch.objects->buffer_views.Remove(view);
}

void FreeMemory(const DeviceDispatch& dispatch, VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* allocator)
{
   if (memory != VK_NULL_HANDLE)
      Notify(&GameEvents::on_free_memory, device, memory);
   if (dispatch.objects && memory != VK_NULL_HANDLE)
   {
      Vk::UnmapMemory(*dispatch.objects, memory);
      if (dispatch.objects->uploads)
         dispatch.objects->uploads->RemoveMemory(memory);
   }
   if (!Live::FinishCopies(dispatch))
      return;
#if DEVELOPMENT
   Stats::RecordFree(device, memory);
#endif
   Stats::TimeMemoryCall(Stats::MemoryCall::FreeMemory, [&] { dispatch.functions.FreeMemory(device, memory, allocator); });
}

VkResult AllocateMemory(const DeviceDispatch& dispatch, VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory)
{
#if DEVELOPMENT
   const int64_t start = Stats::GetTicks();
#endif
   std::optional<Hooks::Vulkan::AddressableMemory> addressable;
   if (dispatch.creation.replaces_address_extension)
      addressable.emplace(*info);
   const VkResult result = dispatch.functions.AllocateMemory(device, addressable ? &addressable->Get() : info, allocator, memory);
#if DEVELOPMENT
   if (result == VK_SUCCESS)
      Stats::RecordAllocation(device, *info, *memory, start);
#endif
   return result;
}

void DestroyBuffer(const DeviceDispatch& dispatch, VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator)
{
   if (buffer != VK_NULL_HANDLE)
      Notify(&GameEvents::on_destroy_buffer, device, buffer);
   if (dispatch.objects && buffer != VK_NULL_HANDLE)
      Vk::RemoveBuffer(*dispatch.objects, buffer);
   Stats::TimeMemoryCall(Stats::MemoryCall::DestroyBuffer, [&] { dispatch.functions.DestroyBuffer(device, buffer, allocator); });
}

VkResult CreateBuffer(const DeviceDispatch& dispatch, VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer)
{
   VkBufferCreateInfo edited = *info;
   Notify(&GameEvents::on_create_buffer, device, edited);
   const auto create = [&] {
      const Readbacks::BufferRequest request(edited);
      const VkBufferCreateInfo& used = (dispatch.objects ? request.Get() : edited);
      VkBufferCreateInfo larger = used;
      larger.size += (dispatch.objects ? HeapTail::GetSize(dispatch, used) : 0);
      bool is_larger = larger.size != used.size;
      const auto call_driver = [&](const VkBufferCreateInfo& made) {
         return Stats::TimeMemoryCall(Stats::MemoryCall::CreateBuffer, [&] { return dispatch.functions.CreateBuffer(device, &made, allocator, buffer); });
      };
      VkResult result = call_driver(larger);
      if (result != VK_SUCCESS && is_larger)
      {
         HeapTail::OnRefused(result);
         is_larger = false;
         result = call_driver(used);
      }
      if (result == VK_SUCCESS && dispatch.objects)
         Vk::AddBuffer(*dispatch.objects, *buffer, used, HeapTail::MakeTail(dispatch, used, is_larger));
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

void GetDeviceBufferMemoryRequirements(const DeviceDispatch& dispatch, VkDevice device, const VkDeviceBufferMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   // Those of the buffer Luma will make of it
   VkBufferCreateInfo edited = *info->pCreateInfo;
   Notify(&GameEvents::on_create_buffer, device, edited);
   const Readbacks::BufferRequest request(edited);
   VkBufferCreateInfo larger = (dispatch.objects ? request.Get() : edited);
   larger.size += (dispatch.objects ? HeapTail::GetSize(dispatch, larger) : 0);
   VkDeviceBufferMemoryRequirements changed = *info;
   changed.pCreateInfo = &larger;
   dispatch.functions.GetDeviceBufferMemoryRequirements(device, &changed, requirements);
}

VkResult BindBufferMemory(const DeviceDispatch& dispatch, VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
   if (dispatch.objects)
      Vk::BindBuffer(*dispatch.objects, buffer, memory, offset);
   const VkResult result = dispatch.functions.BindBufferMemory(device, buffer, memory, offset);
   if (result == VK_SUCCESS)
      Notify(&GameEvents::on_bind_buffer_memory, device, buffer, memory, offset);
   return result;
}

VkResult BindBufferMemory2(const DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkBindBufferMemoryInfo* infos)
{
   for (uint32_t i = 0; dispatch.objects && i < count; i++)
      Vk::BindBuffer(*dispatch.objects, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
   const VkResult result = dispatch.functions.BindBufferMemory2(device, count, infos);
   for (uint32_t i = 0; result == VK_SUCCESS && i < count; i++)
      Notify(&GameEvents::on_bind_buffer_memory, device, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
   return result;
}

VkResult MapMemory(const DeviceDispatch& dispatch, VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** data, bool is_middleware)
{
   VkDeviceSize mapped = GetSizeToMap(dispatch, size, flags);
   VkResult result = dispatch.functions.MapMemory(device, memory, offset, mapped, flags, data);
   if (result != VK_SUCCESS && mapped != size)
      result = dispatch.functions.MapMemory(device, memory, offset, mapped = size, flags, data);
   if (result != VK_SUCCESS)
      return result;
   if (dispatch.objects)
   {
      Vk::MapMemory(*dispatch.objects, memory, offset, mapped, *data);
#if DEVELOPMENT
      Trace::Vulkan::RecordMemoryAccess(dispatch, "vkMapMemory", memory, offset, size);
#endif
   }
   if (!is_middleware) // The middleware's mappings aren't the game's, like on D3D12
      Notify(&GameEvents::on_map, device, memory, offset, size, *data);
   return result;
}

void PreUnmapMemory(const DeviceDispatch& dispatch, VkDevice device, VkDeviceMemory memory, bool is_middleware)
{
   OnUnmap(dispatch, device, memory, "vkUnmapMemory", is_middleware);
}

VkResult MapMemory2(const DeviceDispatch& dispatch, VkDevice device, const VkMemoryMapInfoKHR* info, void** data, bool is_middleware)
{
   VkMemoryMapInfoKHR mapped = *info;
   mapped.size = GetSizeToMap(dispatch, info->size, info->flags);
   VkResult result = dispatch.functions.MapMemory2(device, &mapped, data);
   if (result != VK_SUCCESS && mapped.size != info->size)
   {
      mapped.size = info->size;
      result = dispatch.functions.MapMemory2(device, &mapped, data);
   }
   if (result != VK_SUCCESS)
      return result;
   if (dispatch.objects)
   {
      Vk::MapMemory(*dispatch.objects, info->memory, info->offset, mapped.size, *data);
#if DEVELOPMENT
      Trace::Vulkan::RecordMemoryAccess(dispatch, "vkMapMemory2", info->memory, info->offset, info->size);
#endif
   }
   if (!is_middleware)
      Notify(&GameEvents::on_map, device, info->memory, info->offset, info->size, *data);
   return result;
}

void PreUnmapMemory2(const DeviceDispatch& dispatch, VkDevice device, const VkMemoryUnmapInfoKHR* info, bool is_middleware)
{
   // Reserved memory (VK_EXT_map_memory_placed) isn't the game's to read either
   OnUnmap(dispatch, device, info->memory, "vkUnmapMemory2", is_middleware);
}

void PreFlushMappedMemoryRanges([[maybe_unused]] const DeviceDispatch& dispatch, VkDevice, [[maybe_unused]] uint32_t count, [[maybe_unused]] const VkMappedMemoryRange* ranges)
{
#if DEVELOPMENT
   for (uint32_t i = 0; dispatch.objects && i < count; i++)
      Trace::Vulkan::RecordMemoryAccess(dispatch, "vkFlushMappedMemoryRanges", ranges[i].memory, ranges[i].offset, ranges[i].size);
#endif
}

void PreInvalidateMappedMemoryRanges([[maybe_unused]] const DeviceDispatch& dispatch, VkDevice, [[maybe_unused]] uint32_t count, [[maybe_unused]] const VkMappedMemoryRange* ranges)
{
#if DEVELOPMENT
   for (uint32_t i = 0; dispatch.objects && i < count; i++)
      Trace::Vulkan::RecordMemoryAccess(dispatch, "vkInvalidateMappedMemoryRanges", ranges[i].memory, ranges[i].offset, ranges[i].size, true);
#endif
}

VkDeviceAddress GetBufferDeviceAddress(const DeviceDispatch& dispatch, VkDevice device, const VkBufferDeviceAddressInfo* info)
{
   const VkDeviceAddress address = dispatch.functions.GetBufferDeviceAddress(device, info);
   if (dispatch.objects)
      Vk::AddBufferAddress(*dispatch.objects, info->buffer, address);
   return address;
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
