#include "Handlers/Vulkan/VulkanCommandBufferHandlers.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
#include "Effects/SuperResolution/Vulkan/VulkanSRBridge.hpp"
#endif
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace HeapTail = Resources::HeapTail::Vulkan;
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace MotionVectors = Effects::MotionVectors::Vulkan;
namespace Readbacks = Resources::CBufferReadback::Vulkan;
namespace Upgrades = Resources::Upgrade::Vulkan;

namespace {
VkCommandBuffer GetHandle(VkCommandBuffer command_buffer)
{
   return command_buffer;
}

VkCommandBuffer GetHandle(const VkCommandBufferSubmitInfo& info)
{
   return info.commandBuffer;
}

void SetHandle(VkCommandBuffer& item, VkCommandBuffer command_buffer)
{
   item = command_buffer;
}

void SetHandle(VkCommandBufferSubmitInfo& item, VkCommandBuffer command_buffer)
{
   item = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = command_buffer};
}

// How many of the command buffers a suspended dynamic rendering keeps together, from the first: all of them run or none, with nothing in between
template <typename Item>
size_t CountLinked(const DeviceDispatch& dispatch, std::span<const Item> items)
{
   bool is_suspended = false;
   for (size_t i = 0; i < items.size(); i++)
   {
      const Vk::CommandBuffer* const recorded = dispatch.objects ? Vk::FindCommandBuffer(dispatch, GetHandle(items[i])) : nullptr;
      // One without a pass can be among them
      if (recorded && recorded->state.pass_order != 0)
         is_suspended = recorded->state.suspending;
      if (!is_suspended)
         return i + 1;
   }
   return items.size();
}

// Calls `edit` for each group of linked command buffers, with the list for those to run, and makes it the submit's
template <typename Submit, typename Item, typename Edit>
void EditCommandBuffers(const DeviceDispatch& dispatch, Submit& submit, const Item* Submit::* list, uint32_t Submit::* size, Utils::Vulkan::Arena& arena, Edit&& edit)
{
   std::vector<Item> items;
   std::vector<uint32_t> places; // Of the game's ones they go with
   const std::span game(submit.*list, submit.*size);
   for (size_t first = 0; first < game.size();)
   {
      const std::span<const Item> group = game.subspan(first, CountLinked<Item>(dispatch, game.subspan(first)));
      const size_t before = items.size();
      const size_t added = edit(group, items);
      places.insert(places.end(), added, uint32_t(first));
      for (size_t i = before + added; i < items.size(); i++)
         places.push_back(uint32_t(first + i - before - added));
      first += group.size();
   }
   submit.pNext = Vk::Splits::FitChain(submit, places, arena);
   submit.*list = arena.Copy(items.data(), items.size());
   submit.*size = uint32_t(items.size());
}

// `list` and `size` are the members with the command buffers
template <typename Submit, typename Item>
VkResult HandleSubmit(const DeviceDispatch& dispatch, bool from_game, VkResult(VKAPI_PTR* submit)(VkQueue, uint32_t, const Submit*, VkFence), VkQueue queue, uint32_t count, const Submit* submits,
   VkFence fence, const Item* Submit::* list, uint32_t Submit::* size)
{
   const bool followed = from_game && dispatch.objects;
   // Without the command buffers that mustn't run. Their semaphores and the fence stay, the game waits for them.
   Utils::Vulkan::Arena arena;
   std::vector<Submit> copies;
   if (from_game && Upgrades::HasRefused(dispatch))
   {
      copies.assign(submits, submits + count);
      for (Submit& copy : copies)
      {
         EditCommandBuffers(dispatch, copy, list, size, arena, [&](std::span<const Item> group, std::vector<Item>& items) {
            if (std::ranges::none_of(group, [&](const Item& item) { return Upgrades::IsRefused(dispatch, GetHandle(item)); }))
               items.append_range(group);
            return size_t(0);
         });
      }
      submits = copies.data();
   }
   std::vector<VkCommandBuffer> command_buffers;
   if (followed || (from_game && CommandEvent<&DeviceFunctions::QueueSubmit>::IsNeeded()))
   {
      for (const Submit& info : std::span(submits, count))
      {
         for (const Item& item : std::span(info.*list, info.*size))
            command_buffers.push_back(GetHandle(item));
      }
      Notify(&GameEvents::on_submit, queue, command_buffers);
   }
   if (followed)
   {
      if (Upgrades::FollowsCalls(dispatch))
         Upgrades::OnSubmit(dispatch, command_buffers);
      Vk::OnSubmitWrites(dispatch, command_buffers);
      MotionVectors::OnSubmit(dispatch, command_buffers);
      {
         // What the game's commands read of Luma's exists before they run
         Hooks::Scope::Guard scope;
         Resources::Database::Vulkan::OnSubmit(dispatch, queue, command_buffers);
      }
#if DEVELOPMENT
      // Before: once submitted, the game can write its buffers for the next frame
      Trace::Vulkan::OnSubmit(dispatch, queue, command_buffers);
      Trace::Readback::Vulkan::OnSubmit(dispatch, command_buffers);
#endif
   }
   std::vector<std::shared_ptr<Readbacks::Copy>> readbacks;
   if (followed)
      readbacks = Readbacks::OnSubmit(dispatch, command_buffers);
   // Among them those that copy the contents of the images that were made again
   Live::Submit live(dispatch, from_game, queue);
   std::vector<Submit> live_copies;
   if (live.IsFollowing())
   {
      live_copies.assign(submits, submits + count);
      for (Submit& copy : live_copies)
      {
         EditCommandBuffers(dispatch, copy, list, size, arena, [&](std::span<const Item> group, std::vector<Item>& items) {
            const size_t first = items.size();
            bool all_run = true;
            for (const Item& item : group)
            {
               const auto [runs, before] = live.Add(GetHandle(item));
               if (before != VK_NULL_HANDLE)
                  SetHandle(items.emplace_back(), before);
               all_run &= runs;
            }
            const size_t added = items.size() - first;
            if (all_run)
               items.append_range(group);
            return added;
         });
      }
      submits = live_copies.data();
   }
   else if (from_game && dispatch.live_upgrades)
   {
      for (const Submit& info : std::span(submits, count))
      {
         for (const Item& item : std::span(info.*list, info.*size))
            live.Add(GetHandle(item));
      }
   }
   // Only of those that are left to run
   std::vector<std::shared_ptr<Vk::FirstUse>> first_uses;
   if (followed && dispatch.upscalers)
   {
      for (const Submit& info : std::span(submits, count))
      {
         for (const Item& item : std::span(info.*list, info.*size))
            Vk::GetFirstUses(dispatch, GetHandle(item), first_uses);
      }
   }
   // After: they know the game's command buffers, whose parts all go with the images it began with
   Vk::Splits::GetHandoff get_handoff;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   Effects::SR::Vulkan::SRBridge::Submission upscaled(dispatch, queue, followed ? std::span<const VkCommandBuffer>(command_buffers) : std::span<const VkCommandBuffer>());
   get_handoff = std::bind_front(&Effects::SR::Vulkan::SRBridge::Submission::TakeHandoff, &upscaled);
#endif
   const std::vector<Submit> batches = followed && dispatch.splits ? Vk::Splits::GetBatches(dispatch, std::span(submits, count), arena, get_handoff) : std::vector<Submit>();
   if (!batches.empty())
   {
      submits = batches.data();
      count = uint32_t(batches.size());
   }
   std::optional<Hooks::Vulkan::QueueCall> call(std::in_place, dispatch, queue); // Not before: a wait for the GPU can need another thread's submit
   const VkResult result = submit(queue, count, submits, fence);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   upscaled.Finish(result);
#endif
   if (result == VK_ERROR_DEVICE_LOST)
      Validation::Vulkan::ReportDeviceLost(dispatch, "vkQueueSubmit");
   for (const std::shared_ptr<Vk::FirstUse>& first_use : first_uses)
   {
      if (result == VK_SUCCESS)
         first_use->state = Vk::FirstUse::State::Submitted;
   }
   if (result == VK_SUCCESS)
      Readbacks::OnSubmitted(dispatch, queue, readbacks);
#if DEVELOPMENT
   if (followed && result == VK_SUCCESS)
   {
      Trace::Readback::Vulkan::OnSubmitted(dispatch, queue, command_buffers);
      Trace::DebugDraw::Vulkan::OnSubmitted(dispatch, queue);
   }
#endif
   call.reset(); // It has a lock of its own, which comes before the queue's
   live.Finish(result == VK_SUCCESS);
   return result;
}
} // namespace

VkResult BeginCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo* info)
{
   Variants::OnBeginCommandBuffer(dispatch, command_buffer);
#if DEVELOPMENT
   if (dispatch.objects)
   {
      Trace::Readback::Vulkan::OnRetired(dispatch, command_buffer, 0);
      Trace::Stats::Vulkan::RecordBegin();
   }
#endif
   Live::OnBegin(dispatch, command_buffer, info->flags);
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Begin(info);
   const Upgrades::BeginRequest request(dispatch, command_buffer, *info);
   if (request.IsRefused())
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const HeapTail::BeginRequest heaps(dispatch, command_buffer, request.Get());
   if (dispatch.objects)
   {
      Vk::OnBegin(dispatch, command_buffer, heaps.Get());
      MotionVectors::OnBegin(dispatch, command_buffer, heaps.Get().flags);
   }
   const VkResult result = dispatch.functions.BeginCommandBuffer(command_buffer, &heaps.Get());
   if (result == VK_SUCCESS && CommandEvent<&DeviceFunctions::BeginCommandBuffer>::IsNeeded())
   {
      Notify(&GameEvents::on_begin_command_buffer, command_buffer, *info);
      ResumePass(dispatch, command_buffer);
   }
   return result;
}

VkResult EndCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (CommandEvent<&DeviceFunctions::EndCommandBuffer>::IsNeeded())
   {
      Notify(&GameEvents::on_end_command_buffer, command_buffer);
      ResumePass(dispatch, command_buffer);
   }
   Variants::OnEndCommandBuffer(dispatch, command_buffer);
   if (dispatch.objects)
      Readbacks::OnEndCommandBuffer(dispatch, command_buffer);
   const VkResult result = dispatch.functions.EndCommandBuffer(command_buffer);
   return result == VK_SUCCESS && Upgrades::IsRefused(dispatch, command_buffer) ? VK_ERROR_OUT_OF_HOST_MEMORY : result;
}

void CmdExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkCommandBuffer* secondaries)
{
   if (RunEvent<&DeviceFunctions::CmdExecuteCommands>(dispatch, command_buffer, count, secondaries))
      return;
   std::vector<VkCommandBuffer> fitting, kept;
   std::span executed(secondaries, count);
   executed = Live::ExecuteCommands(dispatch, command_buffer, executed, fitting);
   executed = Upgrades::ExecuteCommands(dispatch, command_buffer, executed, kept);
   if (executed.empty())
      return;
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Vulkan::OnExecuteCommands(dispatch, command_buffer, executed);
#endif
      Vk::OnExecuteCommands(dispatch, command_buffer, executed);
      Resources::Database::Vulkan::OnExecuteCommands(dispatch, command_buffer, executed);
      Readbacks::OnExecuteCommands(dispatch, command_buffer, executed);
#if DEVELOPMENT
      if (Trace::Readback::Vulkan::ExecuteCommands(dispatch, command_buffer, executed))
         return;
#endif
   }
   dispatch.functions.CmdExecuteCommands(command_buffer, uint32_t(executed.size()), executed.data());
}

void PostCreateCommandPool(const DeviceDispatch& dispatch, VkDevice, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks*, VkCommandPool* pool)
{
   if (dispatch.objects)
      Vk::AddCommandPool(*dispatch.objects, *pool, *info);
   Upgrades::AddCommandPool(dispatch, *pool, *info);
}

VkResult AllocateCommandBuffers(const DeviceDispatch& dispatch, VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* command_buffers)
{
   VkResult result = VK_ERROR_DEVICE_LOST;
   {
      Hooks::Scope::Guard scope; // It's the loader's export
      result = dispatch.functions.AllocateCommandBuffers(device, info, command_buffers);
   }
   if (result != VK_SUCCESS)
      return result;
   Upgrades::AddCommandBuffers(dispatch, *info, command_buffers);
   if (dispatch.objects)
      Vk::AddCommandBuffers(*dispatch.objects, *info, command_buffers);
   return result;
}

void PreFreeCommandBuffers(const DeviceDispatch& dispatch, VkDevice, VkCommandPool pool, uint32_t count, const VkCommandBuffer* command_buffers)
{
   if (dispatch.objects)
   {
#if DEVELOPMENT
      for (uint32_t i = 0; i < count; i++)
      {
         if (command_buffers[i])
            Trace::Readback::Vulkan::OnRetired(dispatch, command_buffers[i], 0);
      }
#endif
      Vk::RemoveCommandBuffers(*dispatch.objects, {command_buffers, count});
   }
   Upgrades::RemoveCommandBuffers(dispatch, pool, {command_buffers, count});
}

void PreDestroyCommandPool(const DeviceDispatch& dispatch, VkDevice, VkCommandPool pool, const VkAllocationCallbacks*)
{
   if (dispatch.objects && pool != VK_NULL_HANDLE)
   {
#if DEVELOPMENT
      Trace::Readback::Vulkan::OnRetired(dispatch, VK_NULL_HANDLE, Vk::ToId(pool));
#endif
      Vk::RemovePoolCommandBuffers(*dispatch.objects, pool);
   }
   Upgrades::RemoveCommandPool(dispatch, pool);
}

void PreResetCommandPool(const DeviceDispatch& dispatch, VkDevice, VkCommandPool pool, VkCommandPoolResetFlags)
{
   Live::OnResetPool(dispatch, pool);
   if (dispatch.objects)
      Vk::OnResetCommandPool(*dispatch.objects, pool);
}

void PreResetCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCommandBufferResetFlags)
{
   Live::OnReset(dispatch, command_buffer);
   if (dispatch.objects)
      Vk::OnResetCommandBuffer(*dispatch.objects, command_buffer);
}

VkResult QueueSubmit(const DeviceDispatch& dispatch, bool from_game, VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
   return HandleSubmit(dispatch, from_game, dispatch.functions.QueueSubmit, queue, count, submits, fence, &VkSubmitInfo::pCommandBuffers, &VkSubmitInfo::commandBufferCount);
}

VkResult QueueSubmit2(const DeviceDispatch& dispatch, bool from_game, VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence)
{
   return HandleSubmit(dispatch, from_game, dispatch.functions.QueueSubmit2, queue, count, submits, fence, &VkSubmitInfo2::pCommandBufferInfos, &VkSubmitInfo2::commandBufferInfoCount);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
