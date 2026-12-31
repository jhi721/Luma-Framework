#include "Handlers/Vulkan/VulkanQueueHandlers.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
#include "Effects/SuperResolution/Vulkan/VulkanSRBridge.hpp"
#endif
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace MotionVectors = Effects::MotionVectors::Vulkan;
namespace Readbacks = Resources::CBufferReadback::Vulkan;
namespace Upgrades = Resources::Upgrade::Vulkan;

namespace {
using Vk::Splits::GetHandle;

void SetHandle(VkCommandBuffer& item, VkCommandBuffer command_buffer)
{
   item = command_buffer;
}

void SetHandle(VkCommandBufferSubmitInfo& item, VkCommandBuffer command_buffer)
{
   item = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = command_buffer};
}

// How many command buffers, from the first, a suspended dynamic rendering links: all or none run, nothing in between
template <typename Item>
size_t CountLinked(const DeviceDispatch& dispatch, std::span<const Item> items)
{
   bool is_suspended = false;
   for (size_t i = 0; i < items.size(); i++)
   {
      const Vk::CommandBuffer* const recorded = FindRecorded(dispatch, GetHandle(items[i]));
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

template <typename Submit, typename Item>
VkResult HandleSubmit(const DeviceDispatch& dispatch, bool from_game, VkResult(VKAPI_PTR* submit)(VkQueue, uint32_t, const Submit*, VkFence), VkQueue queue, uint32_t count, const Submit* submits,
   VkFence fence, const Item* Submit::* list, uint32_t Submit::* size)
{
   if (from_game)
   {
#if DEVELOPMENT
      Effects::FG::Vulkan::OnGameSubmit(dispatch, queue);
#endif
      if (Effects::FG::Vulkan::WaitsForWrites(dispatch))
      {
         thread_local std::vector<VkCommandBuffer> submitted; // Keeps its memory
         submitted.clear();
         for (const Submit& info : std::span(submits, count))
         {
            for (const Item& item : std::span(info.*list, info.*size))
               submitted.push_back(GetHandle(item));
         }
         Effects::FG::Vulkan::WaitBeforeWrites(dispatch, submitted);
      }
      else
         Effects::FG::Vulkan::WaitBeforeSubmit(dispatch, queue);
   }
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
   const std::vector<Submit> batches = (followed && dispatch.splits ? Vk::Splits::GetBatches(dispatch, std::span(submits, count), arena, get_handoff) : std::vector<Submit>());
   if (!batches.empty())
   {
      submits = batches.data();
      count = uint32_t(batches.size());
   }
   // Not before: a wait for the GPU can need another thread's submit
   std::optional<Hooks::Vulkan::QueueCall> call(std::in_place, dispatch, queue);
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
   call.reset(); // `live` has its own lock, which comes before the queue's
   live.Finish(result == VK_SUCCESS);
   return result;
}
} // namespace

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
