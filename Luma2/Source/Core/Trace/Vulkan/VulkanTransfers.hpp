#pragma once

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include "Trace/Vulkan/VulkanCapture.hpp"

namespace Luma {
namespace Trace {
namespace Vulkan {
// A command's first region as the trace shows it. A subresource is counted as in D3D, from the mips of its image (0: a buffer).
template <typename Region>
Capture::Copy DescribeRegions(Capture::CopyKind kind, std::span<const Region> regions, uint32_t source_mips, uint32_t target_mips)
{
   Capture::Copy copy = {.kind = kind, .regions = uint32_t(regions.size())};
   if (regions.empty())
      return copy;
   const Region& region = regions.front();
   const auto index = [](const VkImageSubresourceLayers& subresource, uint32_t mips) { return subresource.mipLevel + subresource.baseArrayLayer * mips; };
   const auto offset = [](const VkOffset3D& value) { return std::array{uint64_t(value.x), uint64_t(value.y), uint64_t(value.z)}; };
   const auto box = [](const VkOffset3D& start, const VkExtent3D& extent) {
      return std::array{uint64_t(start.x), uint64_t(start.y), uint64_t(start.z), uint64_t(start.x) + extent.width, uint64_t(start.y) + extent.height, uint64_t(start.z) + extent.depth};
   };
   const auto corners = [](const VkOffset3D(&values)[2]) {
      return std::array{uint64_t(values[0].x), uint64_t(values[0].y), uint64_t(values[0].z), uint64_t(values[1].x), uint64_t(values[1].y), uint64_t(values[1].z)};
   };
   if constexpr (requires { region.size; }) // Between buffers
   {
      copy.destination_offset = {region.dstOffset, 0, 0};
      copy.source_box = {region.srcOffset, 0, 0, region.srcOffset + region.size, 1, 1};
   }
   else if constexpr (requires { region.bufferOffset; })
   {
      copy.buffer_offset = region.bufferOffset;
      if (target_mips != 0)
      {
         copy.destination_subresource = index(region.imageSubresource, target_mips);
         copy.destination_offset = offset(region.imageOffset);
         copy.source_box = box({}, region.imageExtent);
      }
      else
      {
         copy.source_subresource = index(region.imageSubresource, source_mips);
         copy.source_box = box(region.imageOffset, region.imageExtent);
      }
   }
   else
   {
      copy.source_subresource = index(region.srcSubresource, source_mips);
      copy.destination_subresource = index(region.dstSubresource, target_mips);
      if constexpr (requires { region.srcOffsets; })
      {
         copy.source_box = corners(region.srcOffsets);
         copy.destination_offset = offset(region.dstOffsets[0]);
         copy.destination_box = corners(region.dstOffsets);
      }
      else
      {
         copy.source_box = box(region.srcOffset, region.extent);
         copy.destination_offset = offset(region.dstOffset);
      }
   }
   return copy;
}

// While capturing. What the game writes to memory it keeps mapped can't be seen: these tell the range it could or did write, never what.
// Listed under the buffer, when one alone is there.
void RecordMemoryAccess(const DeviceDispatch& dispatch, std::string_view name, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, bool reads = false);
// Before the tracker forgets the mapping
void RecordUnmap(const DeviceDispatch& dispatch, std::string_view name, VkDeviceMemory memory);
// vkCmdUpdateBuffer, whose data the command holds
void RecordBufferUpdate(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize size);
} // namespace Vulkan
} // namespace Trace
} // namespace Luma
#endif
