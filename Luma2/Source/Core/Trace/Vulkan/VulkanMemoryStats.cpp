#include "Trace/Vulkan/VulkanMemoryStats.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <utility>

#include <Windows.h>

#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Trace {
namespace Stats {
namespace Vulkan {
namespace {
constexpr size_t COUNT = size_t(MemoryCall::Count);
constexpr double SLOW_FRAME_MS = 1.0;
constexpr uint64_t REUSE_FRAMES = 1800; // Pool::Options::idle_evict_frames' default

struct CallCounters
{
   std::atomic<uint64_t> count = 0;
   std::atomic<int64_t> ticks = 0;
   std::atomic<int64_t> worst = 0;
};

struct Block
{
   uint32_t type = 0;
   VkDeviceSize size = 0;
};

std::array<CallCounters, COUNT> counters;
std::atomic<int64_t> frame_ticks = 0;
std::atomic<uint64_t> allocated_bytes = 0, largest_allocation = 0, reusable = 0, frames = 0, slow_frames = 0;
std::atomic<int64_t> reusable_ticks = 0, worst_frame = 0;
std::array<std::atomic<uint64_t>, COUNT> last_second = {};

// Presenting thread
int64_t second_start = 0;
std::array<uint64_t, COUNT> second_counts = {};

std::mutex blocks_mutex; // Never held with another lock
std::map<std::pair<VkDevice, VkDeviceMemory>, Block> blocks; // Alive
std::map<std::pair<VkDevice, uint32_t>, std::multimap<VkDeviceSize, uint64_t>> freed; // By type and size: the frame

double GetFrequency()
{
   static const double frequency = [] {
      LARGE_INTEGER value;
      QueryPerformanceFrequency(&value);
      return double(value.QuadPart);
   }();
   return frequency;
}

double ToMs(int64_t ticks)
{
   return double(ticks) * 1000.0 / GetFrequency();
}

template <typename T>
void Raise(std::atomic<T>& value, T candidate)
{
   T current = value.load(std::memory_order_relaxed);
   while (current < candidate && !value.compare_exchange_weak(current, candidate, std::memory_order_relaxed))
      ;
}
} // namespace

int64_t GetTicks()
{
   LARGE_INTEGER value;
   QueryPerformanceCounter(&value);
   return value.QuadPart;
}

int64_t RecordCall(MemoryCall call, int64_t start)
{
   const int64_t ticks = GetTicks() - start;
   CallCounters& counter = counters[size_t(call)];
   counter.count.fetch_add(1, std::memory_order_relaxed);
   counter.ticks.fetch_add(ticks, std::memory_order_relaxed);
   Raise(counter.worst, ticks);
   frame_ticks.fetch_add(ticks, std::memory_order_relaxed);
   return ticks;
}

void RecordAllocation(VkDevice device, const VkMemoryAllocateInfo& info, VkDeviceMemory memory, int64_t start)
{
   const auto* dedicated = Utils::Vulkan::FindInChain<VkMemoryDedicatedAllocateInfo>(info.pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
   const bool is_dedicated = dedicated && (dedicated->image != VK_NULL_HANDLE || dedicated->buffer != VK_NULL_HANDLE);
   const int64_t ticks = RecordCall(is_dedicated ? MemoryCall::AllocateDedicated : MemoryCall::AllocateMemory, start);
   allocated_bytes.fetch_add(info.allocationSize, std::memory_order_relaxed);
   Raise(largest_allocation, uint64_t(info.allocationSize));
   std::scoped_lock lock(blocks_mutex);
   blocks[{device, memory}] = {info.memoryTypeIndex, info.allocationSize};
   std::multimap<VkDeviceSize, uint64_t>& sizes = freed[{device, info.memoryTypeIndex}];
   const uint64_t frame = frames.load(std::memory_order_relaxed);
   for (auto it = sizes.lower_bound(info.allocationSize); it != sizes.end() && it->first <= info.allocationSize * 2;)
   {
      const bool is_kept = frame - it->second <= REUSE_FRAMES;
      it = sizes.erase(it);
      if (!is_kept)
         continue;
      reusable.fetch_add(1, std::memory_order_relaxed);
      reusable_ticks.fetch_add(ticks, std::memory_order_relaxed);
      break;
   }
}

void RecordFree(VkDevice device, VkDeviceMemory memory)
{
   std::scoped_lock lock(blocks_mutex);
   const auto block = blocks.find({device, memory});
   if (block == blocks.end())
      return;
   constexpr size_t MAX_SIZES = 4096;
   std::multimap<VkDeviceSize, uint64_t>& sizes = freed[{device, block->second.type}];
   if (sizes.size() >= MAX_SIZES)
      sizes.erase(sizes.begin());
   sizes.emplace(block->second.size, frames.load(std::memory_order_relaxed));
   blocks.erase(block);
}

void ForgetDevice(VkDevice device)
{
   std::scoped_lock lock(blocks_mutex);
   const auto is_its = [device](const auto& entry) { return entry.first.first == device; };
   std::erase_if(blocks, is_its);
   std::erase_if(freed, is_its);
}

MemoryStats GetMemoryStats()
{
   MemoryStats stats = {.frames = frames,
      .worst_frame_ms = ToMs(worst_frame),
      .slow_frames = slow_frames,
      .allocated_bytes = allocated_bytes,
      .largest_allocation = largest_allocation,
      .reusable = reusable,
      .reusable_ms = ToMs(reusable_ticks)};
   for (size_t i = 0; i < COUNT; i++)
      stats.calls[i] = {counters[i].count, ToMs(counters[i].ticks), ToMs(counters[i].worst), last_second[i]};
   return stats;
}

void CountMemoryFrame()
{
   const int64_t ticks = frame_ticks.exchange(0, std::memory_order_relaxed);
   Raise(worst_frame, ticks);
   if (ToMs(ticks) > SLOW_FRAME_MS)
      slow_frames++;
   frames++;
   const int64_t now = GetTicks();
   if (double(now - second_start) < GetFrequency())
      return;
   second_start = now;
   for (size_t i = 0; i < COUNT; i++)
   {
      const uint64_t count = counters[i].count.load(std::memory_order_relaxed);
      last_second[i].store(count - std::exchange(second_counts[i], count), std::memory_order_relaxed);
   }
}
} // namespace Vulkan
} // namespace Stats
} // namespace Trace
} // namespace Luma
#endif
