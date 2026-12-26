#include <algorithm>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include <intrin.h>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
#include "Effects/SuperResolution/Vulkan/VulkanSRBridge.hpp"
#endif
#include "Hooks/ThirdPartyModules.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"
#if DEVELOPMENT
#include "Profile/HitchRecorder.hpp"
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#include "Trace/Vulkan/VulkanRayTracing.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanTransfers.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
// The driver's part of the game's pipelines, which is where shaders compile
template <typename Call>
VkResult TimePipelines([[maybe_unused]] const Context& context, [[maybe_unused]] const void* caller, Call&& call)
{
#if DEVELOPMENT
   if (context.from_game && Profile::HitchRecorder::IsRecording())
   {
      const int64_t start = Profile::HitchRecorder::GetTicks();
      const VkResult result = call();
      Profile::HitchRecorder::RecordEvent("pipeline", caller, start, Profile::HitchRecorder::GetTicks());
      return result;
   }
#endif
   return call();
}

// `scaling`: what the graphics ones were created with
template <typename Info>
void FollowPipelines(const Context& context, uint32_t count, const Info* infos, const VkPipeline* pipelines, [[maybe_unused]] const Scaling::PipelineRequest* scaling = nullptr)
{
   // Some of them may have worked when the call failed
   for (uint32_t i = 0; context.from_game && i < count; i++)
   {
      if (pipelines[i] == VK_NULL_HANDLE)
         continue;
      // First: the variant is checked against the game's shader, which may be known only from here
      if (context.followed)
      {
         if constexpr (std::is_same_v<Info, VkGraphicsPipelineCreateInfo>)
            Vk::AddPipeline(*context->objects, pipelines[i], infos[i], scaling->IsEdited(i));
         else
            Vk::AddPipeline(*context->objects, pipelines[i], infos[i]);
#if DEVELOPMENT
         if (const std::shared_ptr<const Vk::Pipeline> added = context->objects->pipelines.Find(pipelines[i]))
         {
            if constexpr (std::is_same_v<Info, VkGraphicsPipelineCreateInfo>)
               Trace::Stats::Vulkan::RecordPipeline(*added, &infos[i]);
            else
               Trace::Stats::Vulkan::RecordPipeline(*added, nullptr);
         }
#endif
      }
      if constexpr (std::is_same_v<Info, VkGraphicsPipelineCreateInfo>)
      {
         Variants::OnCreatePipeline(*context.dispatch, pipelines[i], scaling->Get()[i]);
         if (context.followed && Game::Registry::GetVulkanEvents().on_init_graphics_pipeline)
            Notify(&GameEvents::on_init_graphics_pipeline, context->device, infos[i], Vk::GetShaderHashes(*context->objects, infos[i]), pipelines[i]);
      }
      else
      {
         Variants::OnCreatePipeline(*context.dispatch, pipelines[i], infos[i]);
         if (context.followed && Game::Registry::GetVulkanEvents().on_init_compute_pipeline)
            Notify(&GameEvents::on_init_compute_pipeline, context->device, infos[i], Vk::GetShaderHash(*context->objects, infos[i].stage), pipelines[i]);
      }
   }
}

// The code a pipeline has in place of modules
void NotifyShaders(VkDevice device, std::span<const VkPipelineShaderStageCreateInfo> stages)
{
   for (const VkPipelineShaderStageCreateInfo& stage : stages)
   {
      const VkShaderModuleCreateInfo* code = Vk::GetInlineCode(stage);
      if (const std::optional<ShaderStage> known = code ? Vk::GetStage(stage.stage) : std::nullopt)
         NotifyShader(device, *code, known);
   }
}

// The game's create infos as its module wants them, empty for the same
std::vector<VkGraphicsPipelineCreateInfo> EditPipelines(const Context& context, std::span<const VkGraphicsPipelineCreateInfo> infos, Utils::Vulkan::Arena& arena)
{
   if (!context.followed || !Game::Registry::GetVulkanEvents().on_create_graphics_pipeline)
      return {};
   std::vector<VkGraphicsPipelineCreateInfo> edited(infos.begin(), infos.end());
   for (VkGraphicsPipelineCreateInfo& info : edited)
      Notify(&GameEvents::on_create_graphics_pipeline, context->device, info, Vk::GetShaderHashes(*context->objects, info), arena);
   if (std::memcmp(edited.data(), infos.data(), infos.size_bytes()) == 0)
      edited.clear();
   return edited;
}

// The code of a game's module as it's made: the storage images' formats, then the motion vectors, which know the shader by the game's own code.
// `code` holds what changed.
VkShaderModuleCreateInfo PatchModule(const Context& context, const VkShaderModuleCreateInfo& info, std::vector<uint32_t>& code)
{
   if (!context.from_game)
      return info;
   const std::span<const uint32_t> game_code(info.pCode, info.codeSize / sizeof(uint32_t));
   if (context->upgrades)
      code = Upgrades::PatchShader(*context->upgrades, game_code);
   if (context->motion_vectors)
   {
      if (std::vector<uint32_t> invariant = Effects::MotionVectors::Vulkan::PatchShader(*context.dispatch, game_code, code.empty() ? game_code : code); !invariant.empty())
         code = std::move(invariant);
   }
   VkShaderModuleCreateInfo patched = info;
   if (!code.empty())
   {
      patched.codeSize = code.size() * sizeof(uint32_t);
      patched.pCode = code.data();
   }
   return patched;
}

// With the usages Luma's own copies of it need
VkImageCreateInfo GetFollowedInfo(const Context& context, const VkImageCreateInfo& info)
{
   return context.followed ? Live::GetCopyableInfo(*context.dispatch, Vk::GetReadableInfo(*context.dispatch, info)) : info;
}

template <typename Info>
VkResult CreatePass(VkDevice device, VkResult (VKAPI_PTR* DeviceFunctions::*create)(VkDevice, const Info*, const VkAllocationCallbacks*, VkRenderPass*), const Info* info,
   const VkAllocationCallbacks* allocator, VkRenderPass* render_pass)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = (context->functions.*create)(device, info, allocator, render_pass);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   LUMA_FOLLOW(Vk::AddRenderPass(*context->objects, *render_pass, *info))
   Upgrades::AddRenderPass(*context.dispatch, *render_pass, *info);
   Variants::OnCreateRenderPass(*context.dispatch, *render_pass, *info);
   return result;
}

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

// ---- Shaders, pipelines and layouts ----

VkResult VKAPI_CALL DetourCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* allocator, VkShaderModule* module)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   std::vector<uint32_t> code;
   const VkShaderModuleCreateInfo patched = PatchModule(context, *info, code);
   const VkResult result = context->functions.CreateShaderModule(device, &patched, allocator, module);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   if (context.followed)
      Vk::AddModule(*context->objects, *module, *info);
   Variants::OnCreateModule(*context.dispatch, *module, *info);
   NotifyShader(device, *info);
   return result;
}

void VKAPI_CALL DetourDestroyShaderModule(VkDevice device, VkShaderModule module, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.followed && module != VK_NULL_HANDLE)
      Vk::RemoveModule(*context->objects, module);
   if (context.from_game && Variants::KeepModule(*context.dispatch, module, allocator))
      return;
   context->functions.DestroyShaderModule(device, module, allocator);
}

// A game can create pipelines again without their code: all they name is the identifier it asked for earlier
void VKAPI_CALL DetourGetShaderModuleCreateInfoIdentifierEXT(VkDevice device, const VkShaderModuleCreateInfo* info, VkShaderModuleIdentifierEXT* identifier)
{
   LUMA_CONTEXT(device)
   // That of the module Luma makes of it: the driver only has pipelines in its cache with the patched code
   std::vector<uint32_t> code;
   const VkShaderModuleCreateInfo patched = PatchModule(context, *info, code);
   context->functions.GetShaderModuleCreateInfoIdentifierEXT(device, &patched, identifier);
   if (!context.from_game)
      return;
   const std::string_view name(reinterpret_cast<const char*>(identifier->identifier), identifier->identifierSize);
   if (context.followed)
      Vk::AddIdentifier(*context->objects, name, *info);
   Variants::OnIdentifyModule(*context.dispatch, name, *info);
}

VkResult VKAPI_CALL DetourCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   for (uint32_t i = 0; context.from_game && Game::Registry::GetVulkanEvents().on_create_shader && i < count; i++)
      NotifyShaders(device, Vk::GetStages(infos[i]));
   Utils::Vulkan::Arena arena;
   const std::vector<VkGraphicsPipelineCreateInfo> edited = EditPipelines(context, {infos, count}, arena);
   std::optional<Scaling::PipelineRequest> scaling(std::in_place, context.followed, count, edited.empty() ? infos : edited.data());
   const auto create = [&] {
      std::vector<VkGraphicsPipelineCreateInfo> patched =
         Effects::MotionVectors::Vulkan::PatchPipelines(context.from_game ? context->motion_vectors.get() : nullptr, {scaling->Get(), count}, arena);
      for (uint32_t i = 0; context.from_game && context->upgrades && i < count; i++)
      {
         const std::span<const VkPipelineShaderStageCreateInfo> game = Vk::GetStages(patched.empty() ? scaling->Get()[i] : patched[i]);
         std::vector<VkPipelineShaderStageCreateInfo> stages(game.begin(), game.end());
         if (!Upgrades::PatchInlineCode(*context->upgrades, stages, arena))
            continue;
         if (patched.empty())
            patched.assign(scaling->Get(), scaling->Get() + count);
         patched[i].pStages = arena.Copy(stages.data(), stages.size());
      }
      return context->functions.CreateGraphicsPipelines(device, cache, count, patched.empty() ? scaling->Get() : patched.data(), allocator, pipelines);
   };
   const auto destroy = [&] {
      for (uint32_t i = 0; i < count; i++)
         context->functions.DestroyPipeline(device, pipelines[i], allocator);
   };
   VkResult result = TimePipelines(context, _ReturnAddress(), create);
   if (result < VK_SUCCESS && scaling->IsEdited())
   {
      destroy();
      scaling->Refuse();
      result = create();
   }
   const bool refused = result < VK_SUCCESS && !edited.empty();
   if (refused)
   {
      static std::once_flag reported;
      std::call_once(reported, [] { Log::Warning("Vulkan: pipelines couldn't be created as the game's module changed them, the game's own are"); });
      destroy();
      scaling.emplace(false, count, infos);
      result = create();
   }
   FollowPipelines(context, count, refused || edited.empty() ? infos : edited.data(), pipelines, &*scaling);
   return result;
}

VkResult VKAPI_CALL DetourCreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   for (uint32_t i = 0; context.from_game && Game::Registry::GetVulkanEvents().on_create_shader && i < count; i++)
      NotifyShaders(device, {&infos[i].stage, 1});
   Utils::Vulkan::Arena arena;
   std::vector<VkComputePipelineCreateInfo> patched;
   for (uint32_t i = 0; context.from_game && context->upgrades && i < count; i++)
   {
      VkPipelineShaderStageCreateInfo stage = infos[i].stage;
      if (!Upgrades::PatchInlineCode(*context->upgrades, {&stage, 1}, arena))
         continue;
      if (patched.empty())
         patched.assign(infos, infos + count);
      patched[i].stage = stage;
   }
   const VkResult result = TimePipelines(context, _ReturnAddress(),
      [&] { return context->functions.CreateComputePipelines(device, cache, count, patched.empty() ? infos : patched.data(), allocator, pipelines); });
   FollowPipelines(context, count, infos, pipelines);
   return result;
}

void VKAPI_CALL DetourDestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && pipeline != VK_NULL_HANDLE)
   {
      Notify(&GameEvents::on_destroy_pipeline, device, pipeline);
      if (context.followed)
         Vk::RemovePipeline(*context->objects, pipeline);
      Effects::MotionVectors::Vulkan::OnDestroyPipeline(*context.dispatch, pipeline);
      Variants::OnDestroyPipeline(*context.dispatch, pipeline);
      if (Variants::KeepPipeline(*context.dispatch, pipeline, allocator))
         return;
   }
   context->functions.DestroyPipeline(device, pipeline, allocator);
}

VkResult VKAPI_CALL DetourCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkDescriptorSetLayout* layout)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   SamplerPatch patch(context.dispatch, context.followed);
   const VkDescriptorSetLayoutCreateInfo* created = patch.GetSetLayout(*info);
   const VkResult result = context->functions.CreateDescriptorSetLayout(device, created, allocator, layout);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   LUMA_FOLLOW(LUMA_TRACE(Trace::Stats::Vulkan::RecordSetLayout(*info);) Vk::AddSetLayout(*context.dispatch, *layout, *info, *created))
   Variants::OnCreateSetLayout(*context.dispatch, *layout, *info);
   return result;
}

void VKAPI_CALL DetourDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && layout != VK_NULL_HANDLE)
   {
      if (context.followed)
         context->objects->set_layouts.Remove(layout);
      Variants::OnDestroySetLayout(*context.dispatch, layout);
      if (Variants::KeepSetLayout(*context.dispatch, layout, allocator))
         return;
   }
   context->functions.DestroyDescriptorSetLayout(device, layout, allocator);
}

VkResult VKAPI_CALL DetourCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkPipelineLayout* layout)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.CreatePipelineLayout(device, info, allocator, layout);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   LUMA_FOLLOW(LUMA_TRACE(Trace::Stats::Vulkan::RecordPipelineLayout(*info);) Vk::AddPipelineLayout(*context->objects, *layout, *info))
   Variants::OnCreatePipelineLayout(*context.dispatch, *layout, *info);
   return result;
}

void VKAPI_CALL DetourDestroyPipelineLayout(VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.followed && layout != VK_NULL_HANDLE)
      context->objects->pipeline_layouts.Remove(layout);
   if (context.from_game && Variants::KeepPipelineLayout(*context.dispatch, layout, allocator))
      return;
   context->functions.DestroyPipelineLayout(device, layout, allocator);
}

void VKAPI_CALL DetourDestroyRenderPass(VkDevice device, VkRenderPass render_pass, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   LUMA_FOLLOW(Vk::RemoveRenderPass(*context.dispatch, render_pass))
   if (context.from_game)
      Upgrades::RemoveRenderPass(*context.dispatch, render_pass);
   if (context.from_game && Variants::KeepRenderPass(*context.dispatch, render_pass, allocator))
      return;
   context->functions.DestroyRenderPass(device, render_pass, allocator);
}

VkResult VKAPI_CALL DetourCreateShadersEXT(VkDevice device, uint32_t count, const VkShaderCreateInfoEXT* infos, const VkAllocationCallbacks* allocator, VkShaderEXT* shaders)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   // As the modules
   std::vector<VkShaderCreateInfoEXT> patched(infos, infos + count);
   std::vector<std::vector<uint32_t>> codes(count);
   for (uint32_t i = 0; context.from_game && context->upgrades && i < count; i++)
   {
      if (patched[i].codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT)
         codes[i] = Upgrades::PatchShader(*context->upgrades, {static_cast<const uint32_t*>(patched[i].pCode), patched[i].codeSize / sizeof(uint32_t)});
      if (codes[i].empty())
         continue;
      patched[i].codeSize = codes[i].size() * sizeof(uint32_t);
      patched[i].pCode = codes[i].data();
   }
   const VkResult result = context->functions.CreateShadersEXT(device, count, patched.data(), allocator, shaders);
   // Some of them may have worked when the call failed
   for (uint32_t i = 0; context.from_game && i < count; i++)
   {
      if (shaders[i] == VK_NULL_HANDLE)
         continue;
      if (context.followed)
         Vk::AddShaderObject(*context->objects, shaders[i], infos[i]);
      Variants::ShaderObjects::OnCreate(*context.dispatch, shaders[i], infos[i]);
      if (!CommandEvent<&DeviceFunctions::CreateShadersEXT>::IsNeeded())
         continue;
      const bool is_spirv = infos[i].codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT;
      if (const std::optional<ShaderStage> stage = is_spirv ? Vk::GetStage(infos[i].stage) : std::nullopt)
         NotifyShader(device, {.codeSize = infos[i].codeSize, .pCode = static_cast<const uint32_t*>(infos[i].pCode)}, stage);
      const uint32_t hash = is_spirv ? Utils::Hash::CRC32({static_cast<const uint8_t*>(infos[i].pCode), infos[i].codeSize}) : 0;
      Notify(&GameEvents::on_init_shader_object, device, infos[i], hash, shaders[i]);
   }
   return result;
}

void VKAPI_CALL DetourDestroyShaderEXT(VkDevice device, VkShaderEXT shader, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && shader != VK_NULL_HANDLE)
   {
      Notify(&GameEvents::on_destroy_shader_object, device, shader);
      if (context.followed)
         Vk::RemoveShaderObject(*context->objects, shader);
      Variants::ShaderObjects::OnDestroy(*context.dispatch, shader);
   }
   context->functions.DestroyShaderEXT(device, shader, allocator);
}

// ---- Images ----

VkResult VKAPI_CALL DetourCreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator, VkImage* image)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.CreateImage(device, info, allocator, image);
   const VkImageCreateInfo* const game = info;
   VkImageCreateInfo edited = *info;
   if (CommandEvent<&DeviceFunctions::CreateImage>::IsNeeded())
   {
      Notify(&GameEvents::on_create_image, device, edited);
      info = &edited;
   }
   std::optional<Upgrades::ImageRequest> request(std::in_place, *context.dispatch, *info);
   VkImageCreateInfo used = GetFollowedInfo(context, request->Get());
   // Those Live makes again have memory of their own
   if (request->GetUpgrade() && !Live::IsRepeating() && !Upgrades::FitsToldRequirements(*context.dispatch, *game, used))
   {
      request.emplace(*context.dispatch, *info, false);
      used = GetFollowedInfo(context, request->Get());
   }
   const auto create = [&] { return LUMA_TIME(CreateImage, context->functions.CreateImage(device, &used, allocator, image)); };
   VkResult result = create();
   if (result != VK_SUCCESS && used.usage != request->Get().usage)
   {
      used = request->Get();
      result = create();
   }
   const bool upgraded = result == VK_SUCCESS;
   if (!upgraded && (request->GetUpgrade() || used.usage != info->usage))
   {
      used = *info;
      result = create();
   }
   if (result != VK_SUCCESS && info != game)
   {
      used = edited = *game;
      result = create();
   }
   if (result != VK_SUCCESS)
      return result;
   if (upgraded)
      Upgrades::AddImage(*context.dispatch, *image, *request, used.usage);
   LUMA_FOLLOW(Vk::AddImage(*context->objects, *image, used, upgraded ? request->GetGameFormat() : VK_FORMAT_UNDEFINED, request->GetOrigin(), upgraded ? request->GetGameExtent() : used.extent);
      Live::AddImage(*context.dispatch, *image, *game, *info, used))
   Notify(&GameEvents::on_init_image, device, *info, *image);
   return result;
}

void VKAPI_CALL DetourGetDeviceImageMemoryRequirements(VkDevice device, const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   LUMA_CONTEXT(device)
   if (!context.from_game)
      return context->functions.GetDeviceImageMemoryRequirements(device, info, requirements);
   // Those of the image Luma will make of it
   VkImageCreateInfo edited = *info->pCreateInfo;
   Notify(&GameEvents::on_create_image, device, edited);
   const Upgrades::ImageRequest request(*context.dispatch, edited);
   const VkImageCreateInfo used = GetFollowedInfo(context, request.Get());
   VkDeviceImageMemoryRequirements changed = *info;
   changed.pCreateInfo = &used;
   context->functions.GetDeviceImageMemoryRequirements(device, &changed, requirements);
   Upgrades::OnTellRequirements(*context.dispatch, *info, requirements->memoryRequirements);
}

void VKAPI_CALL DetourDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && image != VK_NULL_HANDLE)
      Notify(&GameEvents::on_destroy_image, device, image);
   const bool in_use = context.from_game && !Live::RemoveImage(*context.dispatch, image);
   LUMA_FOLLOW(context->objects->images.Remove(image))
   if (context.from_game && context->upgrades)
      Upgrades::RemoveImage(*context->upgrades, image);
   if (!in_use)
      LUMA_TIME(DestroyImage, context->functions.DestroyImage(device, image, allocator));
}

VkResult VKAPI_CALL DetourCreateImageView(VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.CreateImageView(device, info, allocator, view);
   const VkImageViewCreateInfo used = Upgrades::GetViewInfo(*context.dispatch, *info);
   const VkResult result = context->functions.CreateImageView(device, &used, allocator, view);
   if (result != VK_SUCCESS)
      return result;
   if (!Live::AddImageView(*context.dispatch, *view, *info))
   {
      context->functions.DestroyImageView(device, *view, allocator);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   Upgrades::AddImageView(*context.dispatch, *view, *info);
   LUMA_FOLLOW(Vk::AddImageView(*context->objects, *view, used))
   Notify(&GameEvents::on_init_image_view, device, *info, *view);
   return result;
}

void VKAPI_CALL DetourDestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && view != VK_NULL_HANDLE)
      Notify(&GameEvents::on_destroy_image_view, device, view);
   if (context.from_game)
      Live::RemoveImageView(*context.dispatch, view);
   LUMA_FOLLOW(context->objects->image_views.Remove(view))
   if (context.from_game)
      Upgrades::RemoveImageView(*context.dispatch, view);
   context->functions.DestroyImageView(device, view, allocator);
}

VkResult VKAPI_CALL DetourWriteResourceDescriptorsEXT(VkDevice device, uint32_t count, const VkResourceDescriptorInfoEXT* resources, const VkHostAddressRangeEXT* descriptors)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.WriteResourceDescriptorsEXT(device, count, resources, descriptors);
   Live::OnDescriptorInMemory(*context.dispatch);
   const Upgrades::DescriptorRequest request(*context.dispatch, {resources, count});
   const VkResult result = context->functions.WriteResourceDescriptorsEXT(device, count, request.Get(), descriptors);
   for (uint32_t i = 0; result == VK_SUCCESS && context.followed && i < count; i++)
      Vk::AddDescriptor(*context.dispatch, request.Get()[i], descriptors[i]);
   return result;
}

// ---- Render passes ----

VkResult VKAPI_CALL DetourCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* allocator, VkRenderPass* render_pass)
{
   return CreatePass(device, &DeviceFunctions::CreateRenderPass, info, allocator, render_pass);
}

VkResult VKAPI_CALL DetourCreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* allocator, VkRenderPass* render_pass)
{
   return CreatePass(device, &DeviceFunctions::CreateRenderPass2, info, allocator, render_pass);
}

VkResult VKAPI_CALL DetourCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.CreateFramebuffer(device, info, allocator, framebuffer);
   VkFramebufferCreateInfo used = *info;
   if (!Upgrades::PrepareFramebuffer(*context.dispatch, used))
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const VkResult result = context->functions.CreateFramebuffer(device, &used, allocator, framebuffer);
   if (result != VK_SUCCESS)
      return result;
   Upgrades::AddFramebuffer(*context.dispatch, *framebuffer, *info);
   Live::AddFramebuffer(*context.dispatch, *framebuffer, *info);
   used.renderPass = info->renderPass;
   LUMA_FOLLOW(Vk::AddFramebuffer(*context->objects, *framebuffer, used))
   return result;
}

void VKAPI_CALL DetourDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   LUMA_FOLLOW(context->objects->framebuffers.Remove(framebuffer))
   if (context.from_game)
      Live::RemoveFramebuffer(*context.dispatch, framebuffer);
   if (context.from_game)
      Upgrades::RemoveFramebuffer(*context.dispatch, framebuffer);
   context->functions.DestroyFramebuffer(device, framebuffer, allocator);
}

// ---- Command pools ----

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

// ---- Buffers, memory and descriptors ----

// A creation that only needs recording after it worked
#define LUMA_CREATE_DETOUR(name, Info, Handle, record)                                                                          \
   VkResult VKAPI_CALL Detour##name(VkDevice device, const Info* info, const VkAllocationCallbacks* allocator, Handle* created) \
   {                                                                                                                            \
      LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)                                                                                \
      const VkResult result = context->functions.name(device, info, allocator, created);                                        \
      if (result == VK_SUCCESS && context.followed)                                                                             \
         Vk::record(*context->objects, *created, *info);                                                                        \
      return result;                                                                                                            \
   }
// A destruction that only needs forgetting before it
#define LUMA_DESTROY_DETOUR(name, Handle, forget)                                                       \
   void VKAPI_CALL Detour##name(VkDevice device, Handle handle, const VkAllocationCallbacks* allocator) \
   {                                                                                                    \
      LUMA_CONTEXT(device)                                                                              \
      if (handle != VK_NULL_HANDLE)                                                                     \
         LUMA_EVENT(name, device, handle, allocator)                                                    \
      if (context.followed && handle != VK_NULL_HANDLE)                                                 \
         forget;                                                                                        \
      context->functions.name(device, handle, allocator);                                               \
   }

LUMA_CREATE_DETOUR(CreateBufferView, VkBufferViewCreateInfo, VkBufferView, AddBufferView)
LUMA_CREATE_DETOUR(CreateDescriptorUpdateTemplate, VkDescriptorUpdateTemplateCreateInfo, VkDescriptorUpdateTemplate, AddUpdateTemplate)
LUMA_DESTROY_DETOUR(DestroyBufferView, VkBufferView, context->objects->buffer_views.Remove(handle))
LUMA_DESTROY_DETOUR(DestroySampler, VkSampler, context->objects->samplers.Remove(handle))
LUMA_DESTROY_DETOUR(DestroyDescriptorUpdateTemplate, VkDescriptorUpdateTemplate, context->objects->update_templates.Remove(handle))
LUMA_DESTROY_DETOUR(DestroyDescriptorPool, VkDescriptorPool, Vk::RemoveDescriptorPool(*context->objects, handle))
#undef LUMA_CREATE_DETOUR
#undef LUMA_DESTROY_DETOUR

void VKAPI_CALL DetourFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (memory != VK_NULL_HANDLE)
      LUMA_EVENT(FreeMemory, device, memory, allocator)
   if (context.followed && memory != VK_NULL_HANDLE)
   {
      Vk::UnmapMemory(*context->objects, memory);
      if (context->objects->uploads)
         context->objects->uploads->RemoveMemory(memory);
   }
   if (context.from_game && !Live::FinishCopies(*context.dispatch))
      return;
#if DEVELOPMENT
   if (context.from_game)
      Trace::Stats::Vulkan::RecordFree(device, memory);
#endif
   LUMA_TIME(FreeMemory, context->functions.FreeMemory(device, memory, allocator));
}

VkResult VKAPI_CALL DetourAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
#if DEVELOPMENT
   if (context.from_game)
   {
      const int64_t start = Trace::Stats::Vulkan::GetTicks();
      const VkResult result = context->functions.AllocateMemory(device, info, allocator, memory);
      if (result == VK_SUCCESS)
         Trace::Stats::Vulkan::RecordAllocation(device, *info, *memory, start);
      return result;
   }
#endif
   return context->functions.AllocateMemory(device, info, allocator, memory);
}

void VKAPI_CALL DetourDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (buffer != VK_NULL_HANDLE)
      LUMA_EVENT(DestroyBuffer, device, buffer, allocator)
   if (context.followed && buffer != VK_NULL_HANDLE)
      Vk::RemoveBuffer(*context->objects, buffer);
   LUMA_TIME(DestroyBuffer, context->functions.DestroyBuffer(device, buffer, allocator));
}

VkResult VKAPI_CALL DetourCreateSampler(VkDevice device, const VkSamplerCreateInfo* info, const VkAllocationCallbacks* allocator, VkSampler* sampler)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   VkSamplerCreateInfo edited = *info;
   if (context.from_game)
      Notify(&GameEvents::on_create_sampler, device, edited);
   const VkResult result = context->functions.CreateSampler(device, &edited, allocator, sampler);
   if (result == VK_SUCCESS && context.followed)
      Vk::AddSampler(*context->objects, *sampler, edited);
   return result;
}

VkResult VKAPI_CALL DetourCreateBuffer(VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.CreateBuffer(device, info, allocator, buffer);
   VkBufferCreateInfo edited = *info;
   Notify(&GameEvents::on_create_buffer, device, edited);
   const auto create = [&] {
      const Readbacks::BufferRequest request(edited);
      const VkBufferCreateInfo& used = context.followed ? request.Get() : edited;
      VkBufferCreateInfo larger = used;
      larger.size += context.followed ? HeapTail::GetSize(*context.dispatch, used) : 0;
      bool is_larger = larger.size != used.size;
      VkResult result = LUMA_TIME(CreateBuffer, context->functions.CreateBuffer(device, &larger, allocator, buffer));
      if (result != VK_SUCCESS && is_larger)
      {
         HeapTail::OnRefused(result);
         is_larger = false;
         result = LUMA_TIME(CreateBuffer, context->functions.CreateBuffer(device, &used, allocator, buffer));
      }
      if (result == VK_SUCCESS)
      {
         LUMA_FOLLOW(Vk::AddBuffer(*context->objects, *buffer, used, HeapTail::MakeTail(*context.dispatch, used, is_larger)))
      }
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

void VKAPI_CALL DetourGetDeviceBufferMemoryRequirements(VkDevice device, const VkDeviceBufferMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   LUMA_CONTEXT(device)
   if (!context.from_game)
      return context->functions.GetDeviceBufferMemoryRequirements(device, info, requirements);
   // Those of the buffer Luma will make of it
   VkBufferCreateInfo edited = *info->pCreateInfo;
   Notify(&GameEvents::on_create_buffer, device, edited);
   const Readbacks::BufferRequest request(edited);
   VkBufferCreateInfo larger = context.followed ? request.Get() : edited;
   larger.size += context.followed ? HeapTail::GetSize(*context.dispatch, larger) : 0;
   VkDeviceBufferMemoryRequirements changed = *info;
   changed.pCreateInfo = &larger;
   context->functions.GetDeviceBufferMemoryRequirements(device, &changed, requirements);
}

VkResult VKAPI_CALL DetourBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (context.followed)
      Vk::BindBuffer(*context->objects, buffer, memory, offset);
   const VkResult result = context->functions.BindBufferMemory(device, buffer, memory, offset);
   if (result == VK_SUCCESS && context.from_game)
      Notify(&GameEvents::on_bind_buffer_memory, device, buffer, memory, offset);
   return result;
}

VkResult VKAPI_CALL DetourBindBufferMemory2(VkDevice device, uint32_t count, const VkBindBufferMemoryInfo* infos)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   for (uint32_t i = 0; context.followed && i < count; i++)
      Vk::BindBuffer(*context->objects, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
   const VkResult result = context->functions.BindBufferMemory2(device, count, infos);
   for (uint32_t i = 0; result == VK_SUCCESS && context.from_game && i < count; i++)
      Notify(&GameEvents::on_bind_buffer_memory, device, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
   return result;
}

namespace {
// Luma writes behind the game's descriptor heaps through its mappings, which may end with them. Not for one placed in reserved addresses.
VkDeviceSize GetSizeToMap(const Context& context, VkDeviceSize size, VkMemoryMapFlags flags)
{
   return context.from_game && context.followed && flags == 0 && HeapTail::HasTails(*context.dispatch) ? VK_WHOLE_SIZE : size;
}

// Whether the game's events are told of a mapping: middleware's aren't its, as on D3D12
bool TellsMapping(const Context& context, const void* caller)
{
   return context.from_game && !ThirdPartyModules::IsMiddleware(GetExportCaller(caller));
}
} // namespace

VkResult VKAPI_CALL DetourMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** data)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   VkDeviceSize mapped = GetSizeToMap(context, size, flags);
   VkResult result = context->functions.MapMemory(device, memory, offset, mapped, flags, data);
   if (result != VK_SUCCESS && mapped != size)
      result = context->functions.MapMemory(device, memory, offset, mapped = size, flags, data);
   if (result == VK_SUCCESS && context.followed)
   {
      Vk::MapMemory(*context->objects, memory, offset, mapped, *data);
      LUMA_TRACE(Trace::Vulkan::RecordMemoryAccess(*context.dispatch, "vkMapMemory", memory, offset, size);)
   }
   if (result == VK_SUCCESS && TellsMapping(context, _ReturnAddress()))
      Notify(&GameEvents::on_map, device, memory, offset, size, *data);
   return result;
}

void VKAPI_CALL DetourUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
   LUMA_CONTEXT(device)
   if (TellsMapping(context, _ReturnAddress()))
      Notify(&GameEvents::on_unmap, device, memory);
   if (context.followed)
   {
      LUMA_TRACE(Trace::Vulkan::RecordUnmap(*context.dispatch, "vkUnmapMemory", memory);)
      Vk::UnmapMemory(*context->objects, memory);
   }
   context->functions.UnmapMemory(device, memory);
}

VkResult VKAPI_CALL DetourMapMemory2(VkDevice device, const VkMemoryMapInfoKHR* info, void** data)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   VkMemoryMapInfoKHR mapped = *info;
   mapped.size = GetSizeToMap(context, info->size, info->flags);
   VkResult result = context->functions.MapMemory2(device, &mapped, data);
   if (result != VK_SUCCESS && mapped.size != info->size)
   {
      mapped.size = info->size;
      result = context->functions.MapMemory2(device, &mapped, data);
   }
   if (result == VK_SUCCESS && context.followed)
   {
      Vk::MapMemory(*context->objects, info->memory, info->offset, mapped.size, *data);
      LUMA_TRACE(Trace::Vulkan::RecordMemoryAccess(*context.dispatch, "vkMapMemory2", info->memory, info->offset, info->size);)
   }
   if (result == VK_SUCCESS && TellsMapping(context, _ReturnAddress()))
      Notify(&GameEvents::on_map, device, info->memory, info->offset, info->size, *data);
   return result;
}

VkResult VKAPI_CALL DetourUnmapMemory2(VkDevice device, const VkMemoryUnmapInfoKHR* info)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (TellsMapping(context, _ReturnAddress()))
      Notify(&GameEvents::on_unmap, device, info->memory);
   // Reserved memory (VK_EXT_map_memory_placed) isn't the game's to read either
   if (context.followed)
   {
      LUMA_TRACE(Trace::Vulkan::RecordUnmap(*context.dispatch, "vkUnmapMemory2", info->memory);)
      Vk::UnmapMemory(*context->objects, info->memory);
   }
   return context->functions.UnmapMemory2(device, info);
}

VkResult VKAPI_CALL DetourFlushMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   LUMA_TRACE(for (uint32_t i = 0; context.followed && i < count; i++)
         Trace::Vulkan::RecordMemoryAccess(*context.dispatch, "vkFlushMappedMemoryRanges", ranges[i].memory, ranges[i].offset, ranges[i].size);)
   return context->functions.FlushMappedMemoryRanges(device, count, ranges);
}

VkResult VKAPI_CALL DetourInvalidateMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange* ranges)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   LUMA_TRACE(for (uint32_t i = 0; context.followed && i < count; i++)
         Trace::Vulkan::RecordMemoryAccess(*context.dispatch, "vkInvalidateMappedMemoryRanges", ranges[i].memory, ranges[i].offset, ranges[i].size, true);)
   return context->functions.InvalidateMappedMemoryRanges(device, count, ranges);
}

VkResult VKAPI_CALL DetourAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* info, VkDescriptorSet* sets)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.AllocateDescriptorSets(device, info, sets);
   if (result == VK_SUCCESS && context.followed)
      Vk::AddSets(*context->objects, *info, sets);
   return result;
}

VkResult VKAPI_CALL DetourFreeDescriptorSets(VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet* sets)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (context.followed)
      Vk::RemoveSets(*context->objects, pool, {sets, count});
   return context->functions.FreeDescriptorSets(device, pool, count, sets);
}

VkResult VKAPI_CALL DetourResetDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (context.followed)
      Vk::ResetDescriptorPool(*context->objects, pool);
   return context->functions.ResetDescriptorPool(device, pool, flags);
}

void VKAPI_CALL DetourUpdateDescriptorSets(VkDevice device, uint32_t write_count, const VkWriteDescriptorSet* writes, uint32_t copy_count, const VkCopyDescriptorSet* copies)
{
   LUMA_CONTEXT(device)
   Live::Call live(context.dispatch, context.followed, VK_NULL_HANDLE);
   live.Writes(write_count, writes);
   SamplerPatch patch(context.dispatch, context.followed);
   const VkWriteDescriptorSet* const patched = patch.GetWrites({writes, write_count}).data(); // Before UpdateSets: it sets the selection's `is_exact`
   LUMA_FOLLOW(LUMA_COUNT(SetWrites, write_count + copy_count) Vk::UpdateSets(*context->objects, {writes, write_count}, {copies, copy_count}, patch.GetSelection()))
   context->functions.UpdateDescriptorSets(device, write_count, patched, copy_count, copies);
}

void VKAPI_CALL DetourUpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate update_template, const void* data)
{
   LUMA_CONTEXT(device)
   Live::Call live(context.dispatch, context.followed, VK_NULL_HANDLE);
   live.TemplateData(update_template, data);
   SamplerPatch patch(context.dispatch, context.followed);
   if (const Vk::UpdateTemplate* const found = context.followed ? context->objects->update_templates.Get(update_template) : nullptr)
   {
      LUMA_COUNT(SetWrites, found->count)
      const void* const patched = patch.GetTemplateData(*found, data);
      Vk::UpdateSet(*context->objects, set, *found, data, patch.GetSelection());
      data = patched;
   }
   context->functions.UpdateDescriptorSetWithTemplate(device, set, update_template, data);
}

VkDeviceAddress VKAPI_CALL DetourGetBufferDeviceAddress(VkDevice device, const VkBufferDeviceAddressInfo* info)
{
   LUMA_CONTEXT(device, 0)
   const VkDeviceAddress address = context->functions.GetBufferDeviceAddress(device, info);
   if (context.followed)
      Vk::AddBufferAddress(*context->objects, info->buffer, address);
   return address;
}

void VKAPI_CALL DetourGetDescriptorEXT(VkDevice device, const VkDescriptorGetInfoEXT* info, size_t size, void* descriptor)
{
   LUMA_CONTEXT(device)
   if (context.from_game && info->type != VK_DESCRIPTOR_TYPE_SAMPLER)
      Live::OnDescriptorInMemory(*context.dispatch);
   SamplerPatch patch(context.dispatch, context.followed);
   context->functions.GetDescriptorEXT(device, patch.GetDescriptor(*info), size, descriptor);
   if (context.followed)
      Vk::AddDescriptor(*context->objects, *info, {static_cast<const std::byte*>(descriptor), size});
}

VkResult VKAPI_CALL DetourWriteSamplerDescriptorsEXT(VkDevice device, uint32_t count, const VkSamplerCreateInfo* samplers, const VkHostAddressRangeEXT* descriptors)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   std::vector<VkSamplerCreateInfo> edited;
   if (context.from_game && CommandEvent<&DeviceFunctions::WriteSamplerDescriptorsEXT>::IsNeeded())
   {
      edited.assign(samplers, samplers + count);
      for (VkSamplerCreateInfo& sampler : edited)
         Notify(&GameEvents::on_create_sampler, device, sampler);
      samplers = edited.data();
   }
   SamplerPatch patch(context.dispatch, context.followed);
   samplers = patch.GetSamplers({samplers, count});
   const VkResult result = context->functions.WriteSamplerDescriptorsEXT(device, count, samplers, descriptors);
   for (uint32_t i = 0; result == VK_SUCCESS && context.followed && i < count; i++)
      Vk::AddDescriptor(*context.dispatch, samplers[i], descriptors[i]);
   return result;
}

// ---- Ray tracing and submits ----

VkResult VKAPI_CALL DetourCreateRayTracingPipelinesKHR(VkDevice device, VkDeferredOperationKHR operation, VkPipelineCache cache, uint32_t count,
   const VkRayTracingPipelineCreateInfoKHR* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.CreateRayTracingPipelinesKHR(device, operation, cache, count, infos, allocator, pipelines);
   LUMA_FOLLOW(LUMA_TRACE(if (result >= 0) Trace::Vulkan::AddRayTracingPipelines(*context->objects, result == VK_OPERATION_DEFERRED_KHR ? operation : VK_NULL_HANDLE, {infos, count}, pipelines)))
   return result;
}

VkResult VKAPI_CALL DetourGetDeferredOperationResultKHR(VkDevice device, VkDeferredOperationKHR operation)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = context->functions.GetDeferredOperationResultKHR(device, operation);
   LUMA_FOLLOW(LUMA_TRACE(if (result != VK_NOT_READY) Trace::Vulkan::FinishRayTracingPipelines(*context->objects, operation)))
   return result;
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
