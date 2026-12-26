#include "Trace/GpuTimer.hpp"

#if DEVELOPMENT
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Trace/GpuTimerInternal.hpp"

namespace Luma {
namespace Trace {
namespace GpuTimer {
namespace {
using Hooks::Vulkan::DeviceDispatch;

constexpr uint32_t SLOTS = 16;

struct Slot
{
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   uint64_t present = 0; // Whose timestamp it holds, 0 for a free one
};

// Presenting thread only
struct Timer
{
   VkDevice device = VK_NULL_HANDLE;
   Hooks::Vulkan::DeviceFunctions functions;
   VkQueue queue = VK_NULL_HANDLE;
   double period_ns = 0.0; // 0 when the queue has no timestamps
   uint64_t valid_mask = 0;
   VkQueryPool queries = VK_NULL_HANDLE;
   VkCommandPool commands = VK_NULL_HANDLE;
   std::array<Slot, SLOTS> slots;
   uint64_t present = 0;
   std::optional<std::pair<uint64_t, uint64_t>> last_read; // Present and its ticks

   ~Timer()
   {
      Hooks::Scope::Guard scope;
      for (const Slot& slot : slots)
      {
         if (slot.present != 0)
            functions.WaitForFences(device, 1, &slot.fence, VK_TRUE, UINT64_MAX);
         functions.DestroyFence(device, slot.fence, nullptr);
      }
      functions.DestroyCommandPool(device, commands, nullptr);
      functions.DestroyQueryPool(device, queries, nullptr);
   }
};

std::unique_ptr<Timer> timer;

bool CreateQueries(Timer& created, const DeviceDispatch& dispatch, uint32_t family)
{
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   if (!instance || !instance->get_physical_device_properties)
      return false;
   const std::vector<VkQueueFamilyProperties> families = instance->GetQueueFamilies(dispatch.physical_device);
   const uint32_t valid_bits = family < families.size() ? families[family].timestampValidBits : 0;
   if (valid_bits == 0)
      return false;
   VkPhysicalDeviceProperties properties = {};
   instance->get_physical_device_properties(dispatch.physical_device, &properties);
   created.valid_mask = UINT64_MAX >> (64 - valid_bits);

   const VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SLOTS};
   const VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
   if (created.functions.CreateQueryPool(created.device, &query_info, nullptr, &created.queries) != VK_SUCCESS ||
      created.functions.CreateCommandPool(created.device, &pool_info, nullptr, &created.commands) != VK_SUCCESS)
      return false;
   for (uint32_t i = 0; i < SLOTS; i++)
   {
      Slot& slot = created.slots[i];
      const VkCommandBufferAllocateInfo allocate = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = created.commands, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
      const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      if (created.functions.AllocateCommandBuffers(created.device, &allocate, &slot.command_buffer) != VK_SUCCESS ||
         created.functions.CreateFence(created.device, &fence_info, nullptr, &slot.fence) != VK_SUCCESS ||
         created.functions.BeginCommandBuffer(slot.command_buffer, &begin) != VK_SUCCESS)
         return false;
      // The reset on the GPU: the host's needs a feature of Vulkan 1.2
      created.functions.CmdResetQueryPool(slot.command_buffer, created.queries, i, 1);
      created.functions.CmdWriteTimestamp(slot.command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, created.queries, i);
      if (created.functions.EndCommandBuffer(slot.command_buffer) != VK_SUCCESS)
         return false;
   }
   created.period_ns = double(properties.limits.timestampPeriod); // Last: they work
   return true;
}

void Collect(Timer& timed)
{
   for (uint32_t i = 0; i < SLOTS; i++)
   {
      // Oldest first: the slot of present n is n % SLOTS
      const uint32_t index = uint32_t((timed.present + 1 + i) % SLOTS);
      Slot& slot = timed.slots[index];
      if (slot.present == 0 || timed.functions.GetFenceStatus(timed.device, slot.fence) != VK_SUCCESS)
         continue;
      uint64_t ticks = 0;
      const VkResult result = timed.functions.GetQueryPoolResults(timed.device, timed.queries, index, 1, sizeof(ticks), &ticks, sizeof(ticks), VK_QUERY_RESULT_64_BIT);
      const uint64_t present = std::exchange(slot.present, 0);
      if (result != VK_SUCCESS)
         continue;
      // The counter wraps at its valid bits
      if (timed.last_read && timed.last_read->first + 1 == present)
         Internal::AddFrame(double((ticks - timed.last_read->second) & timed.valid_mask) * timed.period_ns / 1e6);
      timed.last_read = {present, ticks};
   }
}
} // namespace

void Mark(const DeviceDispatch& dispatch, VkQueue queue)
{
   if (timer && timer->queue != queue && Internal::IsRunning() && !Internal::IsStale())
      return; // Another window's present
   if (!Internal::IsRunning() || (timer && Internal::IsStale()))
   {
      timer.reset();
      Internal::End();
      if (!Internal::IsRunning())
         return;
   }
   if (!timer)
   {
      Internal::Begin(dispatch.device);
      timer = std::make_unique<Timer>();
      timer->device = dispatch.device;
      timer->functions = dispatch.functions;
      timer->queue = queue;
      // Its CPU frame times are still worth having
      if (!CreateQueries(*timer, dispatch, Hooks::Vulkan::FindQueueFamily(queue)))
         Log::Warning("Vulkan: the presenting queue has no timestamps, no GPU frame times");
   }
   if (timer->period_ns == 0.0)
      return;
   Collect(*timer);
   timer->present++;
   Slot& slot = timer->slots[timer->present % SLOTS];
   if (slot.present != 0)
      return; // The GPU is a whole ring behind
   timer->functions.ResetFences(timer->device, 1, &slot.fence);
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &slot.command_buffer};
   const Hooks::Vulkan::QueueCall call(dispatch, queue);
   if (timer->functions.QueueSubmit(queue, 1, &submit, slot.fence) == VK_SUCCESS)
      slot.present = timer->present;
}

void Release(const DeviceDispatch& dispatch)
{
   if (!timer || timer->device != dispatch.device)
      return;
   timer.reset();
   Internal::End();
}
} // namespace GpuTimer
} // namespace Trace
} // namespace Luma
#endif
