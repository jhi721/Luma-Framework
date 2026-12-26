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
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
namespace MotionVectors = Effects::MotionVectors::Vulkan;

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
size_t CountLinked(const Context& context, std::span<const Item> items)
{
   bool is_suspended = false;
   for (size_t i = 0; i < items.size(); i++)
   {
      const Vk::CommandBuffer* const recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, GetHandle(items[i])) : nullptr;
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
void EditCommandBuffers(const Context& context, Submit& submit, const Item* Submit::* list, uint32_t Submit::* size, Utils::Vulkan::Arena& arena, Edit&& edit)
{
   std::vector<Item> items;
   std::vector<uint32_t> places; // Of the game's ones they go with
   const std::span game(submit.*list, submit.*size);
   for (size_t first = 0; first < game.size();)
   {
      const std::span<const Item> group = game.subspan(first, CountLinked<Item>(context, game.subspan(first)));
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
VkResult HandleSubmit(const Context& context, VkResult(VKAPI_PTR* submit)(VkQueue, uint32_t, const Submit*, VkFence), VkQueue queue, uint32_t count, const Submit* submits,
   VkFence fence, const Item* Submit::* list, uint32_t Submit::* size)
{
   // Without the command buffers that mustn't run. Their semaphores and the fence stay, the game waits for them.
   Utils::Vulkan::Arena arena;
   std::vector<Submit> copies;
   if (context.from_game && Upgrades::HasRefused(*context.dispatch))
   {
      copies.assign(submits, submits + count);
      for (Submit& copy : copies)
      {
         EditCommandBuffers(context, copy, list, size, arena, [&](std::span<const Item> group, std::vector<Item>& items) {
            if (std::ranges::none_of(group, [&](const Item& item) { return Upgrades::IsRefused(*context.dispatch, GetHandle(item)); }))
               items.append_range(group);
            return size_t(0);
         });
      }
      submits = copies.data();
   }
   std::vector<VkCommandBuffer> command_buffers;
   if (context.followed || (context.from_game && CommandEvent<&DeviceFunctions::QueueSubmit>::IsNeeded()))
   {
      for (const Submit& info : std::span(submits, count))
      {
         for (const Item& item : std::span(info.*list, info.*size))
            command_buffers.push_back(GetHandle(item));
      }
      Notify(&GameEvents::on_submit, queue, command_buffers);
   }
   if (context.followed)
   {
      if (Upgrades::FollowsCalls(*context.dispatch))
         Upgrades::OnSubmit(*context.dispatch, command_buffers);
      Vk::OnSubmitWrites(*context.dispatch, command_buffers);
      Effects::MotionVectors::Vulkan::OnSubmit(*context.dispatch, command_buffers);
      {
         // What the game's commands read of Luma's exists before they run
         Scope::Guard scope;
         Resources::Database::Vulkan::OnSubmit(*context.dispatch, queue, command_buffers);
      }
#if DEVELOPMENT
      // Before: once submitted, the game can write its buffers for the next frame
      Trace::Vulkan::OnSubmit(*context.dispatch, queue, command_buffers);
      Trace::Readback::Vulkan::OnSubmit(*context.dispatch, command_buffers);
#endif
   }
   std::vector<std::shared_ptr<Resources::CBufferReadback::Vulkan::Copy>> readbacks;
   LUMA_FOLLOW(readbacks = Readbacks::OnSubmit(*context.dispatch, command_buffers))
   // Among them those that copy the contents of the images that were made again
   Live::Submit live(*context.dispatch, context.from_game, queue);
   std::vector<Submit> live_copies;
   if (live.IsFollowing())
   {
      live_copies.assign(submits, submits + count);
      for (Submit& copy : live_copies)
      {
         EditCommandBuffers(context, copy, list, size, arena, [&](std::span<const Item> group, std::vector<Item>& items) {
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
   else if (context.from_game && context->live_upgrades)
   {
      for (const Submit& info : std::span(submits, count))
      {
         for (const Item& item : std::span(info.*list, info.*size))
            live.Add(GetHandle(item));
      }
   }
   // Only of those that are left to run
   std::vector<std::shared_ptr<Vk::FirstUse>> first_uses;
   if (context.followed && context->upscalers)
   {
      for (const Submit& info : std::span(submits, count))
      {
         for (const Item& item : std::span(info.*list, info.*size))
            Vk::GetFirstUses(*context.dispatch, GetHandle(item), first_uses);
      }
   }
   // After: they know the game's command buffers, whose parts all go with the images it began with
   Vk::Splits::GetHandoff get_handoff;
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   Effects::SR::Vulkan::SRBridge::Submission upscaled(*context.dispatch, queue, context.followed ? std::span<const VkCommandBuffer>(command_buffers) : std::span<const VkCommandBuffer>());
   get_handoff = std::bind_front(&Effects::SR::Vulkan::SRBridge::Submission::TakeHandoff, &upscaled);
#endif
   const std::vector<Submit> batches = context.followed && context->splits ? Vk::Splits::GetBatches(*context.dispatch, std::span(submits, count), arena, get_handoff) : std::vector<Submit>();
   if (!batches.empty())
   {
      submits = batches.data();
      count = uint32_t(batches.size());
   }
   std::optional<QueueCall> call(std::in_place, *context.dispatch, queue); // Not before: a wait for the GPU can need another thread's submit
   const VkResult result = submit(queue, count, submits, fence);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   upscaled.Finish(result);
#endif
   if (result == VK_ERROR_DEVICE_LOST)
      Validation::Vulkan::ReportDeviceLost(*context.dispatch, "vkQueueSubmit");
   for (const std::shared_ptr<Vk::FirstUse>& first_use : first_uses)
   {
      if (result == VK_SUCCESS)
         first_use->state = Vk::FirstUse::State::Submitted;
   }
   if (result == VK_SUCCESS)
      Readbacks::OnSubmitted(*context.dispatch, queue, readbacks);
#if DEVELOPMENT
   if (context.followed && result == VK_SUCCESS)
   {
      Trace::Readback::Vulkan::OnSubmitted(*context.dispatch, queue, command_buffers);
      Trace::DebugDraw::Vulkan::OnSubmitted(*context.dispatch, queue);
   }
#endif
   call.reset(); // It has a lock of its own, which comes before the queue's
   live.Finish(result == VK_SUCCESS);
   return result;
}
} // namespace

VkResult VKAPI_CALL DetourBeginCommandBuffer(VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo* info)
{
   LUMA_CONTEXT(command_buffer, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.BeginCommandBuffer(command_buffer, info);
   Variants::OnBeginCommandBuffer(*context.dispatch, command_buffer);
   LUMA_FOLLOW(LUMA_TRACE(Trace::Readback::Vulkan::OnRetired(*context.dispatch, command_buffer, 0); Trace::Stats::Vulkan::RecordBegin()))
   Live::OnBegin(*context.dispatch, command_buffer, info->flags);
   Live::Call live(context.dispatch, context.followed, command_buffer);
   live.Begin(info);
   const Upgrades::BeginRequest request(*context.dispatch, command_buffer, *info);
   if (request.IsRefused())
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const HeapTail::BeginRequest heaps(*context.dispatch, command_buffer, request.Get());
   LUMA_FOLLOW(Vk::OnBegin(*context.dispatch, command_buffer, heaps.Get());
      MotionVectors::OnBegin(*context.dispatch, command_buffer, heaps.Get().flags))
   const VkResult result = context->functions.BeginCommandBuffer(command_buffer, &heaps.Get());
   if (result == VK_SUCCESS && CommandEvent<&DeviceFunctions::BeginCommandBuffer>::IsNeeded())
   {
      Notify(&GameEvents::on_begin_command_buffer, command_buffer, *info);
      ResumePass(context, command_buffer);
   }
   return result;
}

VkResult VKAPI_CALL DetourEndCommandBuffer(VkCommandBuffer command_buffer)
{
   LUMA_CONTEXT(command_buffer, VK_ERROR_DEVICE_LOST)
   if (context.from_game && CommandEvent<&DeviceFunctions::EndCommandBuffer>::IsNeeded())
   {
      Notify(&GameEvents::on_end_command_buffer, command_buffer);
      ResumePass(context, command_buffer);
   }
   if (context.from_game)
      Variants::OnEndCommandBuffer(*context.dispatch, command_buffer);
   LUMA_FOLLOW(Readbacks::OnEndCommandBuffer(*context.dispatch, command_buffer))
   const VkResult result = context->functions.EndCommandBuffer(command_buffer);
   return result == VK_SUCCESS && context.from_game && Upgrades::IsRefused(*context.dispatch, command_buffer) ? VK_ERROR_OUT_OF_HOST_MEMORY : result;
}

void VKAPI_CALL DetourCmdExecuteCommands(VkCommandBuffer command_buffer, uint32_t count, const VkCommandBuffer* secondaries)
{
   LUMA_CONTEXT(command_buffer)
   LUMA_EVENT(CmdExecuteCommands, command_buffer, count, secondaries)
   std::vector<VkCommandBuffer> fitting, kept;
   std::span executed(secondaries, count);
   if (context.from_game)
      executed = Live::ExecuteCommands(*context.dispatch, command_buffer, executed, fitting);
   if (context.from_game)
      executed = Upgrades::ExecuteCommands(*context.dispatch, command_buffer, executed, kept);
   if (executed.empty())
      return;
   LUMA_FOLLOW(LUMA_TRACE(Trace::Vulkan::OnExecuteCommands(*context.dispatch, command_buffer, executed);)
         Vk::OnExecuteCommands(*context.dispatch, command_buffer, executed);
      Resources::Database::Vulkan::OnExecuteCommands(*context.dispatch, command_buffer, executed);
      Readbacks::OnExecuteCommands(*context.dispatch, command_buffer, executed);
      LUMA_TRACE(if (Trace::Readback::Vulkan::ExecuteCommands(*context.dispatch, command_buffer, executed)) return))
   context->functions.CmdExecuteCommands(command_buffer, uint32_t(executed.size()), executed.data());
}

VkResult VKAPI_CALL DetourCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks* allocator, VkCommandPool* pool)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.CreateCommandPool(device, info, allocator, pool);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   LUMA_FOLLOW(Vk::AddCommandPool(*context->objects, *pool, *info))
   Upgrades::AddCommandPool(*context.dispatch, *pool, *info);
   return result;
}

VkResult VKAPI_CALL DetourAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* command_buffers)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   VkResult result = VK_ERROR_DEVICE_LOST;
   {
      Scope::Guard scope; // It's the loader's export
      result = context->functions.AllocateCommandBuffers(device, info, command_buffers);
   }
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   Upgrades::AddCommandBuffers(*context.dispatch, *info, command_buffers);
   LUMA_FOLLOW(Vk::AddCommandBuffers(*context->objects, *info, command_buffers))
   return result;
}

void VKAPI_CALL DetourFreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer* command_buffers)
{
   LUMA_CONTEXT(device)
   if (context.followed)
   {
#if DEVELOPMENT
      for (uint32_t i = 0; i < count; i++)
      {
         if (command_buffers[i])
            Trace::Readback::Vulkan::OnRetired(*context.dispatch, command_buffers[i], 0);
      }
#endif
      Vk::RemoveCommandBuffers(*context->objects, {command_buffers, count});
   }
   if (context.from_game)
      Upgrades::RemoveCommandBuffers(*context.dispatch, pool, {command_buffers, count});
   context->functions.FreeCommandBuffers(device, pool, count, command_buffers);
}

void VKAPI_CALL DetourDestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.followed && pool != VK_NULL_HANDLE)
   {
      LUMA_TRACE(Trace::Readback::Vulkan::OnRetired(*context.dispatch, VK_NULL_HANDLE, Vk::ToId(pool));)
      Vk::RemovePoolCommandBuffers(*context->objects, pool);
   }
   if (context.from_game)
      Upgrades::RemoveCommandPool(*context.dispatch, pool);
   context->functions.DestroyCommandPool(device, pool, allocator);
}

VkResult VKAPI_CALL DetourResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (context.from_game)
      Live::OnResetPool(*context.dispatch, pool);
   LUMA_FOLLOW(Vk::OnResetCommandPool(*context->objects, pool))
   return context->functions.ResetCommandPool(device, pool, flags);
}

VkResult VKAPI_CALL DetourResetCommandBuffer(VkCommandBuffer command_buffer, VkCommandBufferResetFlags flags)
{
   LUMA_CONTEXT(command_buffer, VK_ERROR_DEVICE_LOST)
   if (context.from_game)
      Live::OnReset(*context.dispatch, command_buffer);
   LUMA_FOLLOW(Vk::OnResetCommandBuffer(*context->objects, command_buffer))
   return context->functions.ResetCommandBuffer(command_buffer, flags);
}

VkResult VKAPI_CALL DetourQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
   LUMA_CONTEXT(queue, VK_ERROR_DEVICE_LOST)
   return HandleSubmit(context, context->functions.QueueSubmit, queue, count, submits, fence, &VkSubmitInfo::pCommandBuffers, &VkSubmitInfo::commandBufferCount);
}

VkResult VKAPI_CALL DetourQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence)
{
   LUMA_CONTEXT(queue, VK_ERROR_DEVICE_LOST)
   return HandleSubmit(context, context->functions.QueueSubmit2, queue, count, submits, fence, &VkSubmitInfo2::pCommandBufferInfos, &VkSubmitInfo2::commandBufferInfoCount);
}

VkResult VKAPI_CALL DetourQueueBindSparse(VkQueue queue, uint32_t count, const VkBindSparseInfo* binds, VkFence fence)
{
   LUMA_CONTEXT(queue, VK_ERROR_DEVICE_LOST)
   const QueueCall call(*context.dispatch, queue);
   return context->functions.QueueBindSparse(queue, count, binds, fence);
}

VkResult VKAPI_CALL DetourQueueWaitIdle(VkQueue queue)
{
   LUMA_CONTEXT(queue, VK_ERROR_DEVICE_LOST)
   return WaitIdle(*context.dispatch, queue);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
