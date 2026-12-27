#include "Tracking/Vulkan/VulkanSplits.hpp"

#include <algorithm>
#include <atomic>
#include <format>
#include <ranges>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanSplitHooks.hpp"
#include "Log/Log.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Tracking {
namespace Vulkan {
namespace Splits {
namespace {
bool is_enabled = false;

// Back to the device when the game records its command buffer again or frees it
std::shared_ptr<Parts> TakeParts(const DeviceDispatch& dispatch, uint32_t queue_family)
{
   const std::shared_ptr<DeviceState>& state = dispatch.splits;
   std::scoped_lock lock(state->mutex);
   if (state->destroyed)
      return nullptr;
   Parts parts = {.queue_family = queue_family};
   if (const auto found = std::ranges::find(state->free, queue_family, &Parts::queue_family); found != state->free.end())
   {
      parts = std::move(*found);
      state->free.erase(found);
   }
   else
   {
      const VkCommandPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = queue_family};
      if (state->driver.CreateCommandPool(dispatch.device, &info, nullptr, &parts.pool) != VK_SUCCESS)
         return nullptr;
      state->pools.push_back(parts.pool);
   }
   return std::shared_ptr<Parts>(new Parts(std::move(parts)), [device = dispatch.device, weak = std::weak_ptr(state)](Parts* used) {
      const std::unique_ptr<Parts> released(used);
      const std::shared_ptr<DeviceState> owner = weak.lock();
      if (!owner)
         return;
      std::scoped_lock released_lock(owner->mutex);
      if (owner->destroyed)
         return;
      Hooks::Scope::Guard scope;
      // One that can't be reset goes with the device
      if (owner->driver.ResetCommandPool(device, released->pool, 0) != VK_SUCCESS)
         return;
      released->used = 0;
      released->result = VK_SUCCESS;
      owner->free.push_back(std::move(*released));
   });
}

VkResult BeginNext(const DeviceDispatch& dispatch, Parts& parts, VkCommandBufferUsageFlags usage)
{
   const Hooks::Vulkan::DeviceFunctions& driver = dispatch.splits->driver;
   if (parts.used == parts.handles.size())
   {
      const VkCommandBufferAllocateInfo info = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = parts.pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
      VkCommandBuffer allocated = VK_NULL_HANDLE;
      if (const VkResult result = driver.AllocateCommandBuffers(dispatch.device, &info, &allocated); result != VK_SUCCESS)
         return result;
      parts.handles.push_back(allocated);
   }
   const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = usage};
   return driver.BeginCommandBuffer(parts.handles[parts.used], &begin);
}

// What Luma's passes leave bound, so that Restore doesn't bind it
void BindInputs(const DeviceState& state, VkCommandBuffer command_buffer, const SplitInputs& inputs)
{
   const Hooks::Vulkan::DeviceFunctions& driver = state.driver;
   if (const std::optional<IndexBuffer>& index = inputs.index_buffer; index && index->size)
      driver.CmdBindIndexBuffer2(command_buffer, index->buffer, index->offset, *index->size, index->type);
   else if (index)
      driver.CmdBindIndexBuffer(command_buffer, index->buffer, index->offset, index->type);
   // Without the strides, which are a dynamic state
   for (uint32_t slot = 0; slot < inputs.vertex_buffers.size(); slot++)
   {
      const std::optional<VertexBuffer>& vertex = inputs.vertex_buffers[slot];
      if (vertex && vertex->size)
         driver.CmdBindVertexBuffers2(command_buffer, slot, 1, &vertex->buffer, &vertex->offset, &*vertex->size, nullptr);
      else if (vertex)
         driver.CmdBindVertexBuffers(command_buffer, slot, 1, &vertex->buffer, &vertex->offset);
   }
   for (uint32_t slot = 0; slot < inputs.feedback_buffers.size(); slot++)
   {
      if (const std::optional<VertexBuffer>& feedback = inputs.feedback_buffers[slot])
         state.others.CmdBindTransformFeedbackBuffersEXT(command_buffer, slot, 1, &feedback->buffer, &feedback->offset, feedback->size ? &*feedback->size : nullptr);
   }
}

void SetHandle(VkCommandBuffer& item, VkCommandBuffer handle)
{
   item = handle;
}

void SetHandle(VkCommandBufferSubmitInfo& item, VkCommandBuffer handle)
{
   item.commandBuffer = handle;
}

void RemoveWaits(VkSubmitInfo& submit)
{
   submit.waitSemaphoreCount = 0;
   submit.pWaitSemaphores = nullptr;
   submit.pWaitDstStageMask = nullptr;
}

void RemoveWaits(VkSubmitInfo2& submit)
{
   submit.waitSemaphoreInfoCount = 0;
   submit.pWaitSemaphoreInfos = nullptr;
}

void RemoveSignals(VkSubmitInfo& submit)
{
   submit.signalSemaphoreCount = 0;
   submit.pSignalSemaphores = nullptr;
}

void RemoveSignals(VkSubmitInfo2& submit)
{
   submit.signalSemaphoreInfoCount = 0;
   submit.pSignalSemaphoreInfos = nullptr;
}

// A batch's part of the game's chain
const void* CutChain(const void* chain, bool is_first, bool is_last, Utils::Vulkan::Arena& arena)
{
   VkBaseOutStructure head = {};
   VkBaseOutStructure* end = &head;
   for (auto* info = static_cast<const VkBaseInStructure*>(chain); info; info = info->pNext)
   {
      const auto add = [&]<typename Info>(const Info& added) {
         end->pNext = reinterpret_cast<VkBaseOutStructure*>(arena.Copy(&added, 1));
         end = end->pNext;
         end->pNext = nullptr;
      };
      switch (info->sType)
      {
      case VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO:
      {
         VkTimelineSemaphoreSubmitInfo values = *reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(info);
         values.waitSemaphoreValueCount = is_first ? values.waitSemaphoreValueCount : 0;
         values.signalSemaphoreValueCount = is_last ? values.signalSemaphoreValueCount : 0;
         add(values);
         break;
      }
      case VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR:
      {
         VkD3D12FenceSubmitInfoKHR values = *reinterpret_cast<const VkD3D12FenceSubmitInfoKHR*>(info);
         values.waitSemaphoreValuesCount = is_first ? values.waitSemaphoreValuesCount : 0;
         values.signalSemaphoreValuesCount = is_last ? values.signalSemaphoreValuesCount : 0;
         add(values);
         break;
      }
      case VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_KHR:
      {
         VkWin32KeyedMutexAcquireReleaseInfoKHR keys = *reinterpret_cast<const VkWin32KeyedMutexAcquireReleaseInfoKHR*>(info);
         keys.acquireCount = is_first ? keys.acquireCount : 0;
         keys.releaseCount = is_last ? keys.releaseCount : 0;
         add(keys);
         break;
      }
      case VK_STRUCTURE_TYPE_WIN32_KEYED_MUTEX_ACQUIRE_RELEASE_INFO_NV:
      {
         VkWin32KeyedMutexAcquireReleaseInfoNV keys = *reinterpret_cast<const VkWin32KeyedMutexAcquireReleaseInfoNV*>(info);
         keys.acquireCount = is_first ? keys.acquireCount : 0;
         keys.releaseCount = is_last ? keys.releaseCount : 0;
         add(keys);
         break;
      }
      // Of all of a frame's submits
      case VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV: add(*reinterpret_cast<const VkLatencySubmissionPresentIdNV*>(info)); break;
      case VK_STRUCTURE_TYPE_PERFORMANCE_QUERY_SUBMIT_INFO_KHR: add(*reinterpret_cast<const VkPerformanceQuerySubmitInfoKHR*>(info)); break;
      case VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO: add(*reinterpret_cast<const VkProtectedSubmitInfo*>(info)); break;
      case VK_STRUCTURE_TYPE_FRAME_BOUNDARY_EXT:
         if (is_last)
            add(*reinterpret_cast<const VkFrameBoundaryEXT*>(info));
         break;
      case VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO: break; // It only says what is so without it: a split isn't for several cards
      default:
      {
         static std::atomic<bool> logged = false;
         if (!logged.exchange(true))
            Log::Warning("Vulkan: the game submits a split command buffer with a structure Luma doesn't know (VkStructureType {}), left out", int32_t(info->sType));
         break;
      }
      }
   }
   return head.pNext;
}

// Appends the values. What the list lacks for the semaphores before them, which are binary ones then, is zero.
void AddValues(uint32_t& count, const uint64_t*& list, uint32_t semaphores, std::span<const SemaphoreValue> added, Utils::Vulkan::Arena& arena)
{
   std::vector<uint64_t> values(list, list + count);
   values.resize(semaphores);
   for (const SemaphoreValue& value : added)
      values.push_back(value.value);
   count = uint32_t(values.size());
   list = arena.Copy(values.data(), values.size());
}

// Of a chain CutChain made
template <typename Info>
Info* FindOwn(const VkSubmitInfo& submit, VkStructureType type)
{
   return const_cast<Info*>(Utils::Vulkan::FindInChain<Info>(submit.pNext, type));
}

void AddSemaphores(VkSubmitInfo& submit, std::span<const SemaphoreValue> waits, std::span<const SemaphoreValue> signals, Utils::Vulkan::Arena& arena)
{
   auto* timeline = FindOwn<VkTimelineSemaphoreSubmitInfo>(submit, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
   if (!timeline)
   {
      const VkTimelineSemaphoreSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .pNext = submit.pNext};
      submit.pNext = timeline = arena.Copy(&info, 1);
   }
   // Its counts are the semaphores' as well
   auto* const fences = FindOwn<VkD3D12FenceSubmitInfoKHR>(submit, VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR);
   if (!waits.empty())
   {
      AddValues(timeline->waitSemaphoreValueCount, timeline->pWaitSemaphoreValues, submit.waitSemaphoreCount, waits, arena);
      if (fences)
         AddValues(fences->waitSemaphoreValuesCount, fences->pWaitSemaphoreValues, submit.waitSemaphoreCount, waits, arena);
      std::vector<VkSemaphore> semaphores(submit.pWaitSemaphores, submit.pWaitSemaphores + submit.waitSemaphoreCount);
      std::vector<VkPipelineStageFlags> stages(submit.pWaitDstStageMask, submit.pWaitDstStageMask + submit.waitSemaphoreCount);
      semaphores.append_range(waits | std::views::transform(&SemaphoreValue::semaphore));
      stages.resize(semaphores.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      submit.waitSemaphoreCount = uint32_t(semaphores.size());
      submit.pWaitSemaphores = arena.Copy(semaphores.data(), semaphores.size());
      submit.pWaitDstStageMask = arena.Copy(stages.data(), stages.size());
   }
   if (!signals.empty())
   {
      AddValues(timeline->signalSemaphoreValueCount, timeline->pSignalSemaphoreValues, submit.signalSemaphoreCount, signals, arena);
      if (fences)
         AddValues(fences->signalSemaphoreValuesCount, fences->pSignalSemaphoreValues, submit.signalSemaphoreCount, signals, arena);
      std::vector<VkSemaphore> semaphores(submit.pSignalSemaphores, submit.pSignalSemaphores + submit.signalSemaphoreCount);
      semaphores.append_range(signals | std::views::transform(&SemaphoreValue::semaphore));
      submit.signalSemaphoreCount = uint32_t(semaphores.size());
      submit.pSignalSemaphores = arena.Copy(semaphores.data(), semaphores.size());
   }
}

void AddSemaphores(VkSubmitInfo2& submit, std::span<const SemaphoreValue> waits, std::span<const SemaphoreValue> signals, Utils::Vulkan::Arena& arena)
{
   const auto add = [&](uint32_t& count, const VkSemaphoreSubmitInfo*& list, std::span<const SemaphoreValue> added) {
      std::vector<VkSemaphoreSubmitInfo> infos(list, list + count);
      for (const SemaphoreValue& value : added)
         infos.push_back({.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = value.semaphore, .value = value.value, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT});
      count = uint32_t(infos.size());
      list = arena.Copy(infos.data(), infos.size());
   };
   add(submit.waitSemaphoreInfoCount, submit.pWaitSemaphoreInfos, waits);
   add(submit.signalSemaphoreInfoCount, submit.pSignalSemaphoreInfos, signals);
}

template <typename Submit, typename Item>
std::vector<Submit> CutBatches(std::span<const Submit> submits, const GetParts& get_parts, Utils::Vulkan::Arena& arena, const Item* Submit::* list, uint32_t Submit::* size, const GetHandoff& get_handoff)
{
   std::vector<Submit> batches;
   for (const Submit& submit : submits)
   {
      std::vector<std::vector<Item>> cut(1);
      std::vector<const Handoff*> handoffs(1); // Before each
      for (const Item& item : std::span(submit.*list, submit.*size))
      {
         cut.back().push_back(item);
         for (const VkCommandBuffer part : get_parts(GetHandle(item)))
         {
            Item next = item;
            SetHandle(next, part);
            cut.push_back({next});
            handoffs.push_back(get_handoff ? get_handoff(part) : nullptr);
         }
      }
      if (cut.size() == 1)
      {
         batches.push_back(submit);
         continue;
      }
      for (size_t i = 0; i < cut.size(); i++)
      {
         const bool is_first = i == 0, is_last = i + 1 == cut.size();
         Submit& batch = batches.emplace_back(submit);
         batch.pNext = CutChain(submit.pNext, is_first, is_last, arena);
         batch.*list = arena.Copy(cut[i].data(), cut[i].size());
         batch.*size = uint32_t(cut[i].size());
         if (!is_first)
            RemoveWaits(batch);
         if (!is_last)
            RemoveSignals(batch);
         if (handoffs[i])
            AddSemaphores(batch, handoffs[i]->after_waits, handoffs[i]->after_signals, arena);
         if (const Handoff* const next = is_last ? nullptr : handoffs[i + 1])
            AddSemaphores(batch, next->before_waits, next->before_signals, arena);
      }
   }
   return batches;
}

} // namespace

VkCommandBuffer GetHandle(VkCommandBuffer item)
{
   return item;
}

VkCommandBuffer GetHandle(const VkCommandBufferSubmitInfo& item)
{
   return item.commandBuffer;
}

const void* FitChain(const VkSubmitInfo& submit, std::span<const uint32_t> places, Utils::Vulkan::Arena& arena)
{
   const auto* const group = Utils::Vulkan::FindInChain<VkDeviceGroupSubmitInfo>(submit.pNext, VK_STRUCTURE_TYPE_DEVICE_GROUP_SUBMIT_INFO);
   if (!group || group->commandBufferCount == 0)
      return submit.pNext;
   std::vector<uint32_t> masks;
   for (const uint32_t place : places)
      masks.push_back(group->pCommandBufferDeviceMasks[place]);
   VkDeviceGroupSubmitInfo fitting = *group;
   fitting.pNext = CutChain(submit.pNext, true, true, arena);
   fitting.commandBufferCount = uint32_t(masks.size());
   fitting.pCommandBufferDeviceMasks = arena.Copy(masks.data(), masks.size());
   return arena.Copy(&fitting, 1);
}

const void* FitChain(const VkSubmitInfo2& submit, std::span<const uint32_t>, Utils::Vulkan::Arena&)
{
   return submit.pNext;
}

namespace {
std::span<const VkCommandBuffer> FindParts(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   // The game keeps it while it submits it
   const std::shared_ptr<CommandBuffer> found = dispatch.objects->command_buffers.Find(command_buffer);
   return found && found->parts ? std::span<const VkCommandBuffer>(found->parts->handles).first(found->parts->used) : std::span<const VkCommandBuffer>();
}

template <typename Submit, typename Item>
std::vector<Submit> CutSplitBatches(const DeviceDispatch& dispatch, std::span<const Submit> submits, Utils::Vulkan::Arena& arena, const Item* Submit::* list, uint32_t Submit::* size, const GetHandoff& get_handoff)
{
   const bool has_split = std::ranges::any_of(submits, [&](const Submit& submit) {
      return std::ranges::any_of(std::span(submit.*list, submit.*size), [&](const Item& item) { return !FindParts(dispatch, GetHandle(item)).empty(); });
   });
   return has_split ? GetBatches(submits, [&](VkCommandBuffer command_buffer) { return FindParts(dispatch, command_buffer); }, arena, get_handoff) : std::vector<Submit>();
}

// A function that the device has and the game asked for, but that Luma has no detour of. Empty if there is none.
std::string FindUnknownCommand(const DeviceDispatch& dispatch)
{
   DeviceState& state = *dispatch.splits;
   std::scoped_lock lock(state.mutex);
   if (!state.unknown.empty())
      return state.unknown;
   for (const std::string& name : Hooks::Vulkan::GetUnknownCommands(state.checked))
   {
      state.checked++;
      if (dispatch.get_device_proc_addr(dispatch.device, name.c_str()))
      {
         state.unknown = name;
         break;
      }
   }
   return state.unknown;
}
} // namespace

void SetEnabled(bool enabled)
{
   is_enabled = enabled;
}

bool IsEnabled()
{
   return is_enabled;
}

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = is_enabled ? Hooks::Vulkan::FindDevice(device) : nullptr;
   if (!dispatch || !dispatch->objects)
      return;
   const auto state = std::make_shared<DeviceState>();
   state->driver = dispatch->functions;
   Hooks::Vulkan::LoadSplitFunctions(*dispatch, state->others);
   dispatch->splits = state;
   Hooks::Vulkan::RedirectCommands(dispatch->functions);
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (!dispatch.splits)
      return;
   DeviceState& state = *dispatch.splits;
   std::scoped_lock lock(state.mutex);
   state.destroyed = true;
   state.free.clear();
   for (const VkCommandPool pool : std::exchange(state.pools, {}))
      state.driver.DestroyCommandPool(dispatch.device, pool, nullptr);
}

std::string GetSplitError(const DeviceDispatch& dispatch, const CommandBuffer& command_buffer)
{
   if (!dispatch.splits)
      return "the game's module didn't ask for splits";
   if (dispatch.creation.device_group)
      return "the device has several cards";
   if (command_buffer.secondary)
      return "it's a secondary command buffer";
   if (command_buffer.queue_family == UINT32_MAX)
      return "its pool was made before Luma's hooks";
   if (command_buffer.pool_flags & VK_COMMAND_POOL_CREATE_PROTECTED_BIT)
      return "it's a protected command buffer";
   const CommandBuffer::State& state = command_buffer.state;
   if (state.usage & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT)
      return "the game may submit it again while it runs";
   if (state.in_pass && !state.suspended)
      return "it's in a render pass";
   if (state.suspending)
      return "it's between two parts of a suspended dynamic rendering";
   if (state.conditional)
      return "conditional rendering is on";
   if (state.outer_queries > 0)
      return "a query is active";
   if (!state.split_inputs.unfollowed.empty())
      return std::format("the game called {}, which can't be done again", state.split_inputs.unfollowed);
   for (const VkPipelineBindPoint bind_point : {VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE})
   {
      if (std::string error = GetRestoreError(*dispatch.objects, command_buffer, bind_point); !error.empty())
         return error;
   }
   if (const std::string unknown = FindUnknownCommand(dispatch); !unknown.empty())
      return std::format("the game may call {}, which Luma doesn't know", unknown);
   return {};
}

std::expected<void, std::string> Split(const DeviceDispatch& dispatch, CommandBuffer& command_buffer)
{
   if (std::string error = GetSplitError(dispatch, command_buffer); !error.empty())
      return std::unexpected(std::move(error));
   Hooks::Scope::Guard scope;
   const std::shared_ptr<Parts> parts = command_buffer.parts ? command_buffer.parts : TakeParts(dispatch, command_buffer.queue_family);
   if (!parts)
      return std::unexpected("no command pool could be made");
   if (const VkResult result = BeginNext(dispatch, *parts, command_buffer.state.usage); result != VK_SUCCESS)
      return std::unexpected(std::format("no command buffer could be begun ({})", int32_t(result)));
   const VkResult result = dispatch.splits->driver.EndCommandBuffer(GetRecorded(command_buffer));
   if (parts->result == VK_SUCCESS)
      parts->result = result;
   command_buffer.parts = parts;
   parts->used++;

   BindInputs(*dispatch.splits, GetRecorded(command_buffer), command_buffer.state.split_inputs);
   for (const VkPipelineBindPoint bind_point : {VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE})
      Restore(dispatch, command_buffer, bind_point);
   // Luma's own set is bound with them at the next call
   command_buffer.state.clobbered = {true, true};
   return {};
}

VkCommandBuffer GetRecorded(const CommandBuffer& command_buffer)
{
   const Parts* parts = command_buffer.parts.get();
   return parts && parts->used > 0 ? parts->handles[parts->used - 1] : command_buffer.handle;
}

std::vector<VkSubmitInfo> GetBatches(std::span<const VkSubmitInfo> submits, const GetParts& get_parts, Utils::Vulkan::Arena& arena, const GetHandoff& get_handoff)
{
   return CutBatches(submits, get_parts, arena, &VkSubmitInfo::pCommandBuffers, &VkSubmitInfo::commandBufferCount, get_handoff);
}

std::vector<VkSubmitInfo2> GetBatches(std::span<const VkSubmitInfo2> submits, const GetParts& get_parts, Utils::Vulkan::Arena& arena, const GetHandoff& get_handoff)
{
   return CutBatches(submits, get_parts, arena, &VkSubmitInfo2::pCommandBufferInfos, &VkSubmitInfo2::commandBufferInfoCount, get_handoff);
}

std::vector<VkSubmitInfo> GetBatches(const DeviceDispatch& dispatch, std::span<const VkSubmitInfo> submits, Utils::Vulkan::Arena& arena, const GetHandoff& get_handoff)
{
   return CutSplitBatches(dispatch, submits, arena, &VkSubmitInfo::pCommandBuffers, &VkSubmitInfo::commandBufferCount, get_handoff);
}

std::vector<VkSubmitInfo2> GetBatches(const DeviceDispatch& dispatch, std::span<const VkSubmitInfo2> submits, Utils::Vulkan::Arena& arena, const GetHandoff& get_handoff)
{
   return CutSplitBatches(dispatch, submits, arena, &VkSubmitInfo2::pCommandBufferInfos, &VkSubmitInfo2::commandBufferInfoCount, get_handoff);
}
} // namespace Splits
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
