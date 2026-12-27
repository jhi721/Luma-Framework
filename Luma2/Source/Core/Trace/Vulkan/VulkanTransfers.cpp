#if DEVELOPMENT
#include "Trace/Vulkan/VulkanTransfers.hpp"

#include <algorithm>
#include <format>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"

namespace Luma {
namespace Trace {
namespace Vulkan {
void RecordMemoryAccess(const DeviceDispatch& dispatch, std::string_view name, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, bool reads)
{
   if (!Capture::IsCapturing())
      return;
   Capture::Event event = {.type = reads ? Capture::EventType::CpuRead : Capture::EventType::CpuWrite, .thread = GetCurrentThreadId(), .name = std::string(name)};
   const VkDeviceSize end = size == VK_WHOLE_SIZE ? VK_WHOLE_SIZE : offset + size;
   std::vector<std::shared_ptr<Buffer>> buffers = dispatch.objects->buffers.GetAll();
   std::erase_if(buffers, [&](const std::shared_ptr<Buffer>& buffer) { return buffer->memory != memory || buffer->memory_offset >= end || buffer->memory_offset + buffer->size <= offset; });
   std::array<uint64_t, 6> box = {offset, 0, 0, end, 1, 1};
   if (buffers.size() == 1)
   {
      const Buffer& buffer = *buffers.front();
      event.target = Describe(*dispatch.objects, BufferHandle{buffer.handle});
      box[0] = std::max(offset, buffer.memory_offset) - buffer.memory_offset;
      box[3] = std::min(end, buffer.memory_offset + buffer.size) - buffer.memory_offset;
   }
   else
   {
      event.target = Capture::Resource{.id = FormatId(ToId(memory)), .type = "Memory", .debug_name = buffers.empty() ? "" : std::format("{} buffers", buffers.size())};
      if (end == VK_WHOLE_SIZE)
      {
         box[3] = offset; // The size of the memory isn't known, but where its last buffer ends is
         for (const std::shared_ptr<Buffer>& buffer : buffers)
            box[3] = std::max(box[3], buffer->memory_offset + buffer->size);
      }
      event.target->size[0] = uint32_t(std::min<uint64_t>(box[3] - offset, UINT32_MAX));
   }
   event.cpu_access = Capture::CpuAccess{.api_function = std::string(name), .destination_box = box};
   Capture::Add(std::move(event));
}

void RecordUnmap(const DeviceDispatch& dispatch, std::string_view name, VkDeviceMemory memory)
{
   if (!Capture::IsCapturing())
      return;
   std::optional<MappedMemory::Mapping> mapping;
   {
      std::shared_lock lock(dispatch.objects->mapped->mutex);
      if (const auto it = dispatch.objects->mapped->mappings.find(ToId(memory)); it != dispatch.objects->mapped->mappings.end())
         mapping = it->second;
   }
   if (mapping)
      RecordMemoryAccess(dispatch, name, memory, mapping->offset, mapping->size);
}

void RecordBufferUpdate(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize size)
{
   RecordResourceEvent(dispatch, command_buffer, [&](Capture::Event& event) {
      event.type = Capture::EventType::CpuWrite;
      event.name = "vkCmdUpdateBuffer";
      event.target = Describe(*dispatch.objects, BufferHandle{target});
      event.cpu_access = Capture::CpuAccess{.api_function = event.name, .destination_box = std::array<uint64_t, 6>{offset, 0, 0, offset + size, 1, 1}};
   });
}
} // namespace Vulkan
} // namespace Trace
} // namespace Luma
#endif
