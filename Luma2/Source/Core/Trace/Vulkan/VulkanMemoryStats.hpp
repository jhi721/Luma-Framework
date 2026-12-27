#pragma once

#include <array>
#include <cstdint>
#include <string_view>
#include <utility>

#include "Hooks/Vulkan/VulkanFunctions.hpp"

// What the game's own images, buffers and memory cost it in the driver: whether a pool of them could save anything (Resources::Pool has none on Vulkan)
namespace Luma {
namespace Trace {
namespace Stats {
namespace Vulkan {
enum class MemoryCall : uint8_t
{
   AllocateMemory, // Of blocks
   AllocateDedicated, // For one image or buffer (VkMemoryDedicatedAllocateInfo)
   FreeMemory,
   CreateImage,
   DestroyImage,
   CreateBuffer,
   DestroyBuffer,
   Count,
};

#if DEVELOPMENT
inline constexpr std::array<std::string_view, size_t(MemoryCall::Count)> MEMORY_CALL_NAMES = {
   "allocate_memory", "allocate_dedicated", "free_memory", "create_image", "destroy_image", "create_buffer", "destroy_buffer"};

struct MemoryCallStats
{
   uint64_t count = 0;
   double ms = 0.0;
   double worst_ms = 0.0;
   uint64_t last_second = 0; // Of them
};

struct MemoryStats
{
   std::array<MemoryCallStats, size_t(MemoryCall::Count)> calls;
   uint64_t frames = 0;
   double worst_frame_ms = 0.0; // Of all of them in a frame, on all the threads
   uint64_t slow_frames = 0; // More than 1 ms of it
   uint64_t allocated_bytes = 0; // Since the start
   uint64_t largest_allocation = 0;
   // The allocations a pool could have had: memory of the type that was freed not long before, at most twice as large
   uint64_t reusable = 0;
   double reusable_ms = 0.0;
};

// Any thread
int64_t GetTicks();
int64_t RecordCall(MemoryCall call, int64_t start); // The ticks it took
void RecordAllocation(VkDevice device, const VkMemoryAllocateInfo& info, VkDeviceMemory memory, int64_t start);
void RecordFree(VkDevice device, VkDeviceMemory memory);
void ForgetDevice(VkDevice device);
MemoryStats GetMemoryStats();
// Presenting thread
void CountMemoryFrame();
#endif

// The game's call in the driver
template <typename Call>
auto TimeMemoryCall([[maybe_unused]] MemoryCall kind, Call&& call)
{
#if DEVELOPMENT
   struct Timer
   {
      ~Timer() { RecordCall(kind, start); }

      MemoryCall kind;
      int64_t start = GetTicks();
   } timer{kind};
#endif
   return std::forward<Call>(call)();
}
} // namespace Vulkan
} // namespace Stats
} // namespace Trace
} // namespace Luma
