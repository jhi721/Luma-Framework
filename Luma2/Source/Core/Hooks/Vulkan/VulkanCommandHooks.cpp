#include <algorithm>
#include <array>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Game/Vulkan/VulkanDrawEvents.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#if DEVELOPMENT
#include "Trace/FrameCapture.hpp"
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanRayTracing.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanTransfers.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
namespace MotionVectors = Effects::MotionVectors::Vulkan;
using Game::CommandEvents::Vulkan::ForEachBindPoint;

// Whether its module has put the game's shaders back (Variants::UseOriginal)
bool UsesOriginal(const Context& context, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point)
{
   const Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr;
   return recorded && recorded->state.uses_original[bind_point];
}

// The game's, as the pass being recorded needs it. `original`: without the replaced shaders.
void BindPipeline(const Context& context, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline, bool original = false)
{
   const bool graphics = bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
   const std::shared_ptr<const Variants::Built> variant =
      Variants::FindVariant(*context.dispatch, command_buffer, bind_point, pipeline, graphics ? Upgrades::GetTargetFormats(*context.dispatch, command_buffer) : nullptr, original);
   context->functions.CmdBindPipeline(command_buffer, bind_point, variant ? variant->handle : pipeline);
   Variants::ShaderObjects::OnBindPipeline(*context.dispatch, command_buffer, bind_point);
   if (graphics)
      Upgrades::OnBindPipeline(*context.dispatch, command_buffer, pipeline, variant ? variant->formats : nullptr);
   const Variants::Rebound rebound = Variants::OnBindPipeline(*context.dispatch, command_buffer, bind_point, pipeline, variant);
   LUMA_FOLLOW(LUMA_COUNT(PipelineBinds, 1) Vk::OnBindPipeline(*context.dispatch, command_buffer, bind_point, pipeline, variant, rebound.luma ? rebound.luma->set : Resources::LumaCBuffers::Vulkan::Set()))
   if (Vk::CommandBuffer* recorded = original && context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr)
      recorded->state.uses_original[bind_point] = true;
   if (rebound.lost)
      BindPipeline(context, command_buffer, rebound.lost->bind_point, rebound.lost->game);
}

// After the game's shader objects of the bind point were bound, or `variant` in their place
void OnBindShaders(const Context& context, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, const std::shared_ptr<const Variants::Built>& variant)
{
   const Variants::Rebound rebound = Variants::OnBindPipeline(*context.dispatch, command_buffer, bind_point, VK_NULL_HANDLE, variant);
   if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
      Upgrades::OnBindPipeline(*context.dispatch, command_buffer, VK_NULL_HANDLE, nullptr);
   if (Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr)
      Vk::SetVariant(*recorded, bind_point, variant, rebound.luma ? rebound.luma->set : Resources::LumaCBuffers::Vulkan::Set());
}

void HandleCall(const Context& context, VkCommandBuffer command_buffer, const Vk::Call& call, const std::function<void()>& original)
{
   const bool scales = Scaling::ScalesViewports();
   if (scales)
      Scaling::BeforeCall(*context.dispatch, command_buffer, call.compute);
   if (Upgrades::FollowsCalls(*context.dispatch))
      Upgrades::OnCall(*context.dispatch, command_buffer, call.compute);
   const auto handle = [&](const std::function<void()>& run) {
#if DEVELOPMENT
      Trace::Vulkan::HandleCall(*context.dispatch, command_buffer, call, run);
#else
      Game::DrawEvents::Vulkan::Run(*context.dispatch, command_buffer, call, run);
#endif
   };
   if (call.compute || (!scales && !context->motion_vectors))
      handle(original);
   else
   {
      handle([&] {
         Scaling::BindRects(*context.dispatch, command_buffer);
         MotionVectors::OnDraw(*context.dispatch, command_buffer, call);
         original();
      });
   }
   if (call.compute)
      Vk::OnDispatchWrites(*context.dispatch, command_buffer);
   if (scales)
      Scaling::AfterCall(*context.dispatch, command_buffer, call.compute);
}

// Device generated commands name the pipeline they run with, which must be the bound one: a replaced one steps aside for them. Nothing for
// shader objects, whose replaced ones do too, null for the pipelines of an execution set, which aren't replaced.
template <typename Run>
void RunGenerated(const Context& context, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, std::optional<VkPipeline> pipeline, Run&& run)
{
   if (!context.from_game || bind_point > VK_PIPELINE_BIND_POINT_COMPUTE)
      return run();
   if (!pipeline)
   {
      const bool replaced = Variants::ShaderObjects::GetVariant(*context.dispatch, command_buffer, bind_point) != nullptr;
      const auto bind = [&](bool original) {
         if (replaced)
            OnBindShaders(context, command_buffer, bind_point, Variants::ShaderObjects::Rebind(*context.dispatch, command_buffer, bind_point, original));
      };
      bind(true);
      Variants::BindLuma(*context.dispatch, command_buffer, bind_point == VK_PIPELINE_BIND_POINT_COMPUTE);
      run();
      bind(false);
      return;
   }
   if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS && Upgrades::GetTargetFormats(*context.dispatch, command_buffer))
   {
      static std::once_flag reported;
      std::call_once(reported, [] { Log::Warning("Upgrades: device generated commands can't draw to upgraded images, their pipelines are made for the game's formats: what they draw is lost"); });
      return;
   }
   const bool replaced = *pipeline != VK_NULL_HANDLE && !UsesOriginal(context, command_buffer, bind_point) && Variants::FindVariant(*context.dispatch, command_buffer, bind_point, *pipeline, nullptr);
   if (replaced)
   {
      static std::once_flag reported;
      std::call_once(reported, [] { Log::Warning("Vulkan: device generated commands run the game's shaders, not the replaced ones"); });
      context->functions.CmdBindPipeline(command_buffer, bind_point, *pipeline);
      LUMA_FOLLOW(Vk::OnBindPipeline(*context.dispatch, command_buffer, bind_point, *pipeline, nullptr, {}))
      if (Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr)
         Vk::BindSets(*context.dispatch, *recorded, bind_point, nullptr);
   }
   else
      Variants::BindLuma(*context.dispatch, command_buffer, bind_point == VK_PIPELINE_BIND_POINT_COMPUTE);
   run();
   if (replaced)
      BindPipeline(context, command_buffer, bind_point, *pipeline);
}

// What the passes of a callback undid, for a command that reads it without being a draw or a dispatch
void RestoreClobbered(const Context& context, VkCommandBuffer command_buffer)
{
   if (Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr)
   {
      Scope::Guard scope;
      Vk::RestoreClobbered(*context.dispatch, *recorded);
   }
}

// Rays run none of the replaced shaders, and may read the push data that Luma's have. They also read heaps and offsets of descriptor buffers.
template <typename Run>
void RunRays(const Context& context, VkCommandBuffer command_buffer, Run&& run)
{
   RestoreClobbered(context, command_buffer);
   const std::optional<Variants::LumaBinding> luma = context.from_game ? Variants::RestorePushData(*context.dispatch, command_buffer) : std::nullopt;
   run();
   if (luma)
      Variants::Bind(*context.dispatch, command_buffer, *luma);
}

VkPipelineBindPoint GetBindPoint(VkShaderStageFlags stages)
{
   return stages == VK_SHADER_STAGE_COMPUTE_BIT        ? VK_PIPELINE_BIND_POINT_COMPUTE
      : (stages & VK_SHADER_STAGE_RAYGEN_BIT_KHR) != 0 ? VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR
                                                       : VK_PIPELINE_BIND_POINT_GRAPHICS;
}

std::optional<VkPipeline> GetPipeline(const VkGeneratedCommandsInfoEXT& info)
{
   for (auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
   {
      if (chain->sType == VK_STRUCTURE_TYPE_GENERATED_COMMANDS_PIPELINE_INFO_EXT)
         return reinterpret_cast<const VkGeneratedCommandsPipelineInfoEXT*>(chain)->pipeline;
      if (chain->sType == VK_STRUCTURE_TYPE_GENERATED_COMMANDS_SHADER_INFO_EXT)
         return std::nullopt;
   }
   return VK_NULL_HANDLE;
}

// `data` with Luma's samplers
const void* PushWithTemplate(const Context& context, SamplerPatch& patch, VkCommandBuffer command_buffer, VkDescriptorUpdateTemplate update_template,
   VkPipelineLayout layout, uint32_t set, const void* data)
{
   const Vk::UpdateTemplate* const found = context->objects->update_templates.Get(update_template);
   if (!found)
      return data;
   if (Game::Registry::GetVulkanEvents().on_push_descriptors)
   {
      Notify(&GameEvents::on_push_descriptors, command_buffer, found->bind_point, layout, set, Vk::GetWrites(*found, data));
      ResumePass(context, command_buffer);
   }
   LUMA_COUNT(PushedDescriptors, found->count)
   const void* const patched = patch.GetTemplateData(*found, data);
   Vk::OnPushDescriptors(*context.dispatch, command_buffer, found->bind_point, layout, set, *found, data, patch.GetSelection());
   return patched;
}

// The pipeline bound before the pass was for other formats than its
void RebindPipeline(const Context& context, VkCommandBuffer command_buffer)
{
   if (const VkPipeline pipeline = Upgrades::GetPipelineToRebind(*context.dispatch, command_buffer); pipeline != VK_NULL_HANDLE)
      BindPipeline(context, command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline, UsesOriginal(context, command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS));
}

VkRenderPassBeginInfo GetPassToBegin(const Context& context, VkCommandBuffer command_buffer, const VkRenderPassBeginInfo& info, VkSubpassContents contents)
{
   VkRenderPassBeginInfo begin = info;
   if (!context.from_game)
      return begin;
   if (context.followed)
      Scaling::GrowRenderArea(*context.dispatch, begin);
   Upgrades::BeginRenderPass(*context.dispatch, command_buffer, begin);
   RebindPipeline(context, command_buffer);
   LUMA_FOLLOW(LUMA_COUNT(RenderPasses, 1) Vk::OnBeginRenderPass(*context.dispatch, command_buffer, begin, contents);
      MotionVectors::OnBeginPass(*context.dispatch, command_buffer);
      begin.renderPass = Vk::GetPassToBegin(*context.dispatch, command_buffer, begin.renderPass))
   return begin;
}

// After it ended
void OnEndPass(const Context& context, VkCommandBuffer command_buffer)
{
   LUMA_FOLLOW(Vk::FinishPass(*context.dispatch, command_buffer))
   // With the attachments in the layouts the game's pass leaves them in, and ahead of what reads the resolved images
   if (context.from_game)
      Upgrades::ResolveAfterPass(*context.dispatch, command_buffer);
   LUMA_FOLLOW(LUMA_TRACE(if (Trace::DebugDraw::IsActive()) Trace::DebugDraw::Vulkan::CapturePassEnd(*context.dispatch, command_buffer);)
         MotionVectors::OnEndPass(*context.dispatch, command_buffer);
      Vk::OnEndPass(*context.dispatch, command_buffer);
      Readbacks::OnEndPass(*context.dispatch, command_buffer))
   if (!context.from_game)
      return;
   Upgrades::EndPass(*context.dispatch, command_buffer);
   Notify(&GameEvents::on_end_pass, command_buffer);
}

template <typename Value>
void SetRange(std::vector<Value>& values, uint32_t first, uint32_t count, const Value* set)
{
   if (values.size() < first + count)
      values.resize(first + count);
   std::copy_n(set, count, values.begin() + first);
}

template <typename Value>
void SetFaces(Vk::CommandBuffer::State& state, VkStencilFaceFlags faces, Value VkStencilOpState::* member, Value value)
{
   if (faces & VK_STENCIL_FACE_FRONT_BIT)
      state.fixed.depth_stencil.front.*member = value;
   if (faces & VK_STENCIL_FACE_BACK_BIT)
      state.fixed.depth_stencil.back.*member = value;
}

template <typename Set>
void SetBlend(Vk::CommandBuffer::State& state, uint32_t first, uint32_t count, Set&& set)
{
   std::vector<Vk::BlendTarget>& targets = state.blend.targets;
   if (targets.size() < first + count)
      targets.resize(first + count);
   for (uint32_t i = 0; i < count; i++)
      set(targets[first + i], i);
}

// The rects of a call to run again. One, as most calls have, fits into the std::function that keeps it.
template <typename Rect>
class KeptRects
{
public:
   KeptRects(const Rect* rects, uint32_t count)
   {
      if (count == 1)
         kept = *rects;
      else
         kept = std::vector(rects, rects + count);
   }

   const Rect* data() const { return std::holds_alternative<Rect>(kept) ? std::get_if<Rect>(&kept) : std::get_if<std::vector<Rect>>(&kept)->data(); }

   size_t size() const { return std::holds_alternative<Rect>(kept) ? 1 : std::get_if<std::vector<Rect>>(&kept)->size(); }

private:
   std::variant<Rect, std::vector<Rect>> kept;
};

// The range an array's command sets
constexpr uint64_t GetPart(uint32_t first, uint32_t count)
{
   return uint64_t(first) << 32 | count;
}

// Of a temporary, which lives until the call it's passed to returns
template <typename Value>
const Value* GetAddress(const Value& value)
{
   return &value;
}

// The chains of the two have no structure yet
Vk::Replay KeepLocations(const VkRenderingAttachmentLocationInfoKHR& info)
{
   return [count = info.colorAttachmentCount, locations = info.pColorAttachmentLocations ? std::vector(info.pColorAttachmentLocations, info.pColorAttachmentLocations + info.colorAttachmentCount) : std::vector<uint32_t>()](
             const DeviceFunctions& functions, VkCommandBuffer command_buffer) {
      const VkRenderingAttachmentLocationInfoKHR kept = {
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR, .colorAttachmentCount = count, .pColorAttachmentLocations = locations.empty() ? nullptr : locations.data()};
      functions.CmdSetRenderingAttachmentLocations(command_buffer, &kept);
   };
}

Vk::Replay KeepInputIndices(const VkRenderingInputAttachmentIndexInfoKHR& info)
{
   const auto keep = [](const uint32_t* index) { return index ? std::optional(*index) : std::nullopt; };
   return [count = info.colorAttachmentCount, colors = info.pColorAttachmentInputIndices ? std::vector(info.pColorAttachmentInputIndices, info.pColorAttachmentInputIndices + info.colorAttachmentCount) : std::vector<uint32_t>(),
             depth = keep(info.pDepthInputAttachmentIndex), stencil = keep(info.pStencilInputAttachmentIndex)](const DeviceFunctions& functions, VkCommandBuffer command_buffer) {
      const VkRenderingInputAttachmentIndexInfoKHR kept = {.sType = VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR,
         .colorAttachmentCount = count,
         .pColorAttachmentInputIndices = colors.empty() ? nullptr : colors.data(),
         .pDepthInputAttachmentIndex = depth ? &*depth : nullptr,
         .pStencilInputAttachmentIndex = stencil ? &*stencil : nullptr};
      functions.CmdSetRenderingInputAttachmentIndices(command_buffer, &kept);
   };
}

Vk::Replay KeepDepthBias(const VkDepthBiasInfoEXT& info)
{
   const auto* representation = Utils::Vulkan::FindInChain<VkDepthBiasRepresentationInfoEXT>(info.pNext, VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT);
   return [info, representation = representation ? std::optional(*representation) : std::nullopt](const DeviceFunctions& functions, VkCommandBuffer command_buffer) {
      VkDepthBiasInfoEXT kept = info;
      kept.pNext = nullptr;
      std::optional<VkDepthBiasRepresentationInfoEXT> kept_representation = representation;
      if (kept_representation)
      {
         kept_representation->pNext = nullptr;
         kept.pNext = &*kept_representation;
      }
      functions.CmdSetDepthBias2EXT(command_buffer, &kept);
   };
}

void BeginQuery(Vk::CommandBuffer::State& state)
{
   (state.in_pass ? state.queries : state.outer_queries)++;
}

void OnEndQuery(const Context& context, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr;
   if (!recorded)
      return;
   uint32_t& active = recorded->state.in_pass ? recorded->state.queries : recorded->state.outer_queries;
   if (active == 0)
      return;
   active--;
   LUMA_TRACE(if (recorded->state.in_pass) Trace::Readback::Vulkan::ReadDeferred(*context.dispatch, *recorded);)
}

void OnEndConditional(const Context& context, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr;
   if (!recorded)
      return;
   recorded->state.conditional = false;
   if (recorded->state.in_pass)
      OnEndQuery(context, command_buffer);
}

#if DEVELOPMENT
using Trace::Capture::CopyKind;
using Trace::Capture::Event;
using Trace::Capture::EventType;
using Trace::Vulkan::BufferHandle;
using Trace::Vulkan::ImageHandle;

template <typename Source, typename Target, typename Region>
void RecordCopy(const Context& context, VkCommandBuffer command_buffer, const char* name, CopyKind kind, Source source, Target target, const Region* regions, uint32_t count)
{
   if (!Trace::Capture::IsRecording())
      return;
   Trace::Vulkan::RecordResourceEvent(*context.dispatch, command_buffer, [&](Event& event) {
      event.type = EventType::Copy;
      event.name = name;
      event.source = Trace::Vulkan::Describe(*context->objects, source);
      event.target = Trace::Vulkan::Describe(*context->objects, target);
      const auto get_mips = [](const Trace::Capture::Resource& resource) { return resource.type == "Buffer" ? 0 : std::max(resource.size[3], 1u); };
      event.copy = Trace::Vulkan::DescribeRegions(kind, std::span(regions, count), get_mips(*event.source), get_mips(*event.target));
      if (kind == CopyKind::Resolve)
         event.copy->resolve_format = event.target->format;
   });
}

template <typename Target>
void RecordClear(const Context& context, VkCommandBuffer command_buffer, const char* name, Target target, const std::array<float, 4>& values)
{
   if (!Trace::Capture::IsRecording())
      return;
   Trace::Vulkan::RecordResourceEvent(*context.dispatch, command_buffer, [&](Event& event) {
      event.type = EventType::Clear;
      event.name = name;
      event.target = Trace::Vulkan::Describe(*context->objects, target);
      event.clear_values = values;
   });
}

void RecordAttachmentClears(const Context& context, VkCommandBuffer command_buffer, std::span<const VkClearAttachment> clears)
{
   const Vk::CommandBuffer* recorded = Trace::Capture::IsRecording() ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr;
   if (!recorded)
      return;
   const Vk::Targets& targets = recorded->state.targets;
   for (const VkClearAttachment& clear : clears)
   {
      const bool is_color = (clear.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
      std::shared_ptr<const Vk::ImageView> view;
      if (!is_color)
         view = (clear.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) ? targets.depth.view : targets.stencil.view;
      else if (clear.colorAttachment < targets.colors.size())
         view = targets.colors[clear.colorAttachment].view;
      if (!view || !view->image)
         continue;
      const float* color = clear.clearValue.color.float32;
      RecordClear(context, command_buffer, "vkCmdClearAttachments", ImageHandle{view->image->handle},
         is_color ? std::array{color[0], color[1], color[2], color[3]}
                  : std::array{clear.clearValue.depthStencil.depth, float(clear.clearValue.depthStencil.stencil), 0.f, 0.f});
   }
}
#endif
} // namespace

// ---- Pipelines, shader objects and descriptors ----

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

void VKAPI_CALL DetourCmdBindPipeline(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline)
{
   LUMA_CONTEXT(command_buffer)
   if (context.from_game)
      BindPipeline(context, command_buffer, bind_point, pipeline);
   else
      context->functions.CmdBindPipeline(command_buffer, bind_point, pipeline);
}

void VKAPI_CALL DetourCmdPreprocessGeneratedCommandsEXT(VkCommandBuffer command_buffer, const VkGeneratedCommandsInfoEXT* info, VkCommandBuffer state)
{
   LUMA_CONTEXT(command_buffer)
   RestoreClobbered(context, state);
   RunGenerated(context, state, GetBindPoint(info->shaderStages), GetPipeline(*info), [&] { context->functions.CmdPreprocessGeneratedCommandsEXT(command_buffer, info, state); });
}

// One call for the trace, of the bound pipeline: what the GPU made of it, and the pipelines it picks from an execution set, aren't known
void VKAPI_CALL DetourCmdExecuteGeneratedCommandsEXT(VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoEXT* info)
{
   LUMA_CONTEXT(command_buffer)
   const auto run = [&] { context->functions.CmdExecuteGeneratedCommandsEXT(command_buffer, preprocessed, info); };
   const VkPipelineBindPoint bind_point = GetBindPoint(info->shaderStages);
   RunGenerated(context, command_buffer, bind_point, GetPipeline(*info), [&] {
      const char* const name =
         info->indirectExecutionSet != VK_NULL_HANDLE ? "vkCmdExecuteGeneratedCommandsEXT (the GPU picks the shaders from a set)" : "vkCmdExecuteGeneratedCommandsEXT";
      if (context.followed && bind_point != VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR)
         return HandleCall(context, command_buffer, {.name = name, .compute = bind_point == VK_PIPELINE_BIND_POINT_COMPUTE, .indirect = true}, run);
      LUMA_FOLLOW(LUMA_TRACE(Trace::Vulkan::RecordTraceRays(*context.dispatch, command_buffer, name, {}, true)))
      if (bind_point == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR)
         return RunRays(context, command_buffer, run);
      run();
   });
}

void VKAPI_CALL DetourCmdExecuteGeneratedCommandsNV(VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoNV* info)
{
   LUMA_CONTEXT(command_buffer)
   const auto run = [&] { context->functions.CmdExecuteGeneratedCommandsNV(command_buffer, preprocessed, info); };
   RunGenerated(context, command_buffer, info->pipelineBindPoint, info->pipeline, [&] {
      if (context.followed)
         return HandleCall(context, command_buffer,
            {.name = "vkCmdExecuteGeneratedCommandsNV", .compute = info->pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE, .indirect = true}, run);
      run();
   });
}

void VKAPI_CALL DetourCmdBindShadersEXT(VkCommandBuffer command_buffer, uint32_t count, const VkShaderStageFlagBits* stages, const VkShaderEXT* shaders)
{
   LUMA_CONTEXT(command_buffer)
   if (!context.from_game)
      return context->functions.CmdBindShadersEXT(command_buffer, count, stages, shaders);
   Variants::ShaderObjects::Bind(*context.dispatch, command_buffer, {stages, count}, shaders);
   LUMA_FOLLOW(LUMA_COUNT(ShaderObjectBinds, count) Vk::OnBindShaders(*context.dispatch, command_buffer, {stages, count}, shaders))
   // They take the place of the pipelines, replaced ones included
   for (const VkPipelineBindPoint bind_point : {VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE})
   {
      if (std::ranges::any_of(std::span(stages, count), [&](VkShaderStageFlagBits stage) { return (stage == VK_SHADER_STAGE_COMPUTE_BIT) == (bind_point == VK_PIPELINE_BIND_POINT_COMPUTE); }))
         OnBindShaders(context, command_buffer, bind_point, Variants::ShaderObjects::GetVariant(*context.dispatch, command_buffer, bind_point));
   }
}

#define LUMA_UNWRAP(...) __VA_ARGS__
// One that binds the game's descriptors, which can unbind Luma's set: sets above the bound one only stay when the ones up to it were bound with
// a compatible layout. `change` gives the call the images of `live`, the last argument is what follows it, and gives the call Luma's samplers with `patch`.
#define LUMA_DESCRIPTOR_DETOUR(name, parameters, arguments, change, ...)   \
   void VKAPI_CALL Detour##name parameters                                 \
   {                                                                       \
      LUMA_CONTEXT(command_buffer)                                         \
      Live::Call live(context.dispatch, context.followed, command_buffer); \
      live.change;                                                         \
      LUMA_EVENT(name, LUMA_UNWRAP arguments)                              \
      SamplerPatch patch(context.dispatch, context.followed);              \
      LUMA_FOLLOW(__VA_ARGS__)                                             \
      context->functions.name arguments;                                   \
      if (context.from_game)                                               \
         Variants::OnBindSets(*context.dispatch, command_buffer);          \
   }

LUMA_DESCRIPTOR_DETOUR(CmdBindDescriptorSets,
   (VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet* sets,
      uint32_t offset_count, const uint32_t* offsets),
   (command_buffer, bind_point, layout, first, count, sets, offset_count, offsets), Sets(count, sets),
   LUMA_COUNT(SetBinds, count)
      const std::span<const VkDescriptorSet>
         bound = patch.GetSets(command_buffer, {sets, count});
   Vk::OnBindSets(*context.dispatch, command_buffer, bind_point, layout, first, {sets, count}, bound, {offsets, offset_count});
   sets = bound.data())
LUMA_DESCRIPTOR_DETOUR(CmdPushDescriptorSet,
   (VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, uint32_t count, const VkWriteDescriptorSet* writes),
   (command_buffer, bind_point, layout, set, count, writes), Writes(count, writes),
   LUMA_COUNT(PushedDescriptors, count)
      const VkWriteDescriptorSet* const patched = patch.GetWrites({writes, count}).data();
   Vk::OnPushDescriptors(*context.dispatch, command_buffer, bind_point, layout, set, {writes, count}, patch.GetSelection());
   writes = patched)
LUMA_DESCRIPTOR_DETOUR(CmdBindDescriptorSets2, (VkCommandBuffer command_buffer, const VkBindDescriptorSetsInfoKHR* info), (command_buffer, info), Sets(info),
   const VkBindDescriptorSetsInfoKHR* bound = patch.GetSets(command_buffer, *info);
   ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) {
      LUMA_COUNT(SetBinds, info->descriptorSetCount)
      Vk::OnBindSets(*context.dispatch, command_buffer, bind_point, info->layout, info->firstSet, {info->pDescriptorSets, info->descriptorSetCount},
         {bound->pDescriptorSets, bound->descriptorSetCount}, {info->pDynamicOffsets, info->dynamicOffsetCount});
   });
   info = bound)
LUMA_DESCRIPTOR_DETOUR(CmdPushDescriptorSet2, (VkCommandBuffer command_buffer, const VkPushDescriptorSetInfoKHR* info), (command_buffer, info), Writes(info),
   const VkPushDescriptorSetInfoKHR* const patched = patch.GetPush(*info);
   ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) {
      LUMA_COUNT(PushedDescriptors, info->descriptorWriteCount)
      Vk::OnPushDescriptors(*context.dispatch, command_buffer, bind_point, info->layout, info->set, {info->pDescriptorWrites, info->descriptorWriteCount}, patch.GetSelection());
   });
   info = patched)
LUMA_DESCRIPTOR_DETOUR(CmdPushDescriptorSetWithTemplate,
   (VkCommandBuffer command_buffer, VkDescriptorUpdateTemplate update_template, VkPipelineLayout layout, uint32_t set, const void* data),
   (command_buffer, update_template, layout, set, data), TemplateData(update_template, data), data = PushWithTemplate(context, patch, command_buffer, update_template, layout, set, data))
LUMA_DESCRIPTOR_DETOUR(CmdPushDescriptorSetWithTemplate2, (VkCommandBuffer command_buffer, const VkPushDescriptorSetWithTemplateInfoKHR* info), (command_buffer, info), TemplateData(info),
   VkPushDescriptorSetWithTemplateInfoKHR& push = patch.template_push;
   push = *info;
   push.pData = PushWithTemplate(context, patch, command_buffer, info->descriptorUpdateTemplate, info->layout, info->set, info->pData);
   info = &push)
#undef LUMA_DESCRIPTOR_DETOUR

// The same without images
#define LUMA_BIND_DETOUR(name, parameters, arguments, ...)        \
   void VKAPI_CALL Detour##name parameters                        \
   {                                                              \
      LUMA_CONTEXT(command_buffer)                                \
      LUMA_EVENT(name, LUMA_UNWRAP arguments)                     \
      LUMA_FOLLOW(__VA_ARGS__)                                    \
      context->functions.name arguments;                          \
      if (context.from_game)                                      \
         Variants::OnBindSets(*context.dispatch, command_buffer); \
   }

LUMA_BIND_DETOUR(CmdBindDescriptorBuffersEXT, (VkCommandBuffer command_buffer, uint32_t count, const VkDescriptorBufferBindingInfoEXT* buffers),
   (command_buffer, count, buffers), Vk::OnBindDescriptorBuffers(*context.dispatch, command_buffer, {buffers, count}))
LUMA_BIND_DETOUR(CmdSetDescriptorBufferOffsetsEXT,
   (VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const uint32_t* buffers, const VkDeviceSize* offsets),
   (command_buffer, bind_point, layout, first, count, buffers, offsets),
   LUMA_COUNT(DescriptorBufferOffsets, count)
      Vk::OnSetDescriptorBufferOffsets(*context.dispatch, command_buffer, bind_point, layout, first, {buffers, count}, offsets))
LUMA_BIND_DETOUR(CmdSetDescriptorBufferOffsets2EXT, (VkCommandBuffer command_buffer, const VkSetDescriptorBufferOffsetsInfoEXT* info), (command_buffer, info), const auto follow = [&](VkPipelineBindPoint bind_point) {
      LUMA_COUNT(DescriptorBufferOffsets, info->setCount)
      Vk::OnSetDescriptorBufferOffsets(*context.dispatch, command_buffer, bind_point, info->layout, info->firstSet, {info->pBufferIndices, info->setCount}, info->pOffsets); }; ForEachBindPoint(info->stageFlags, follow); if (Vk::HasRayStages(*context.dispatch, info->stageFlags)) follow(VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR))
LUMA_BIND_DETOUR(CmdBindDescriptorBufferEmbeddedSamplersEXT, (VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set),
   (command_buffer, bind_point, layout, set), Vk::OnBindEmbeddedSamplers(*context.dispatch, command_buffer, bind_point, layout, set))
LUMA_BIND_DETOUR(CmdBindDescriptorBufferEmbeddedSamplers2EXT, (VkCommandBuffer command_buffer, const VkBindDescriptorBufferEmbeddedSamplersInfoEXT* info), (command_buffer, info),
   ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) { Vk::OnBindEmbeddedSamplers(*context.dispatch, command_buffer, bind_point, info->layout, info->set); }))
#undef LUMA_BIND_DETOUR

void VKAPI_CALL DetourCmdPushDataEXT(VkCommandBuffer command_buffer, const VkPushDataInfoEXT* info)
{
   LUMA_CONTEXT(command_buffer)
   LUMA_EVENT(CmdPushDataEXT, command_buffer, info)
   LUMA_FOLLOW(LUMA_COUNT(PushConstants, 1) Vk::OnPushData(*context.dispatch, command_buffer, info->offset, {static_cast<const std::byte*>(info->data.address), info->data.size}))
   context->functions.CmdPushDataEXT(command_buffer, info);
   if (context.from_game)
      Variants::OnPushData(*context.dispatch, command_buffer, info->offset, {static_cast<const std::byte*>(info->data.address), info->data.size});
}

// ---- Render passes ----

void VKAPI_CALL DetourCmdBeginRenderPass(VkCommandBuffer command_buffer, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
{
   LUMA_CONTEXT(command_buffer)
   Live::Call live(context.dispatch, context.followed, command_buffer);
   live.BeginPass(info);
   LUMA_EVENT(CmdBeginRenderPass, command_buffer, info, contents)
   const VkRenderPassBeginInfo begin = GetPassToBegin(context, command_buffer, *info, contents);
   context->functions.CmdBeginRenderPass(command_buffer, &begin, contents);
}

void VKAPI_CALL DetourCmdBeginRenderPass2(VkCommandBuffer command_buffer, const VkRenderPassBeginInfo* info, const VkSubpassBeginInfo* subpass)
{
   LUMA_CONTEXT(command_buffer)
   Live::Call live(context.dispatch, context.followed, command_buffer);
   live.BeginPass(info);
   LUMA_EVENT(CmdBeginRenderPass2, command_buffer, info, subpass)
   const VkRenderPassBeginInfo begin = GetPassToBegin(context, command_buffer, *info, subpass->contents);
   context->functions.CmdBeginRenderPass2(command_buffer, &begin, subpass);
}

// A command that is followed once it's passed on, by the function `follow`
#define LUMA_AFTER_DETOUR(name, parameters, arguments, follow) \
   void VKAPI_CALL Detour##name parameters                     \
   {                                                           \
      LUMA_CONTEXT(command_buffer)                             \
      context->functions.name arguments;                       \
      follow(context, command_buffer);                         \
   }

LUMA_AFTER_DETOUR(CmdEndRenderPass, (VkCommandBuffer command_buffer), (command_buffer), OnEndPass)
LUMA_AFTER_DETOUR(CmdEndRenderPass2, (VkCommandBuffer command_buffer, const VkSubpassEndInfo* end), (command_buffer, end), OnEndPass)
LUMA_AFTER_DETOUR(CmdEndRendering, (VkCommandBuffer command_buffer), (command_buffer), OnEndPass)
LUMA_AFTER_DETOUR(CmdEndRendering2, (VkCommandBuffer command_buffer, const VkRenderingEndInfoKHR* info), (command_buffer, info), OnEndPass)

void VKAPI_CALL DetourCmdBeginRendering(VkCommandBuffer command_buffer, const VkRenderingInfo* info)
{
   LUMA_CONTEXT(command_buffer)
   if (!context.from_game)
      return context->functions.CmdBeginRendering(command_buffer, info);
   Live::Call live(context.dispatch, context.followed, command_buffer);
   live.BeginRendering(info);
   if (info->flags & VK_RENDERING_RESUMING_BIT)
      LUMA_FOLLOW(Vk::OnResumeRendering(*context.dispatch, command_buffer))
   LUMA_EVENT(CmdBeginRendering, command_buffer, info)
   VkRenderingInfo scaled = *info;
   if (context.followed)
      Scaling::GrowRenderArea(*context.dispatch, scaled);
   const Upgrades::RenderingRequest request(*context.dispatch, command_buffer, scaled);
   RebindPipeline(context, command_buffer);
   info = &request.Get();
   LUMA_FOLLOW(LUMA_COUNT(DynamicRenderings, 1) Vk::OnBeginRendering(*context.dispatch, command_buffer, *info);
      MotionVectors::OnBeginPass(*context.dispatch, command_buffer);
      info = Vk::GetRenderingToBegin(*context.dispatch, command_buffer, info))
   context->functions.CmdBeginRendering(command_buffer, info);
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

// ---- Copies of images ----

// Only the copies of images to buffers write one
template <typename... Arguments>
void FollowBufferWrite(const Context&, const Arguments&...)
{
}

void FollowBufferWrite(const Context& context, VkCommandBuffer command_buffer, VkImage, VkImageLayout, VkBuffer target, uint32_t, const VkBufferImageCopy*)
{
   Vk::OnWriteWholeBuffer(*context.dispatch, command_buffer, target);
}

void FollowBufferWrite(const Context& context, VkCommandBuffer command_buffer, const VkCopyImageToBufferInfo2* info)
{
   Vk::OnWriteWholeBuffer(*context.dispatch, command_buffer, info->dstBuffer);
}

// One Luma can do in the game's place: `convert` tells. `copy` are the arguments with the images. The last argument is what follows it.
#define LUMA_COPY_DETOUR(name, parameters, arguments, copy, convert, ...)                     \
   void VKAPI_CALL Detour##name parameters                                                    \
   {                                                                                          \
      LUMA_CONTEXT(command_buffer)                                                            \
      Live::Call live(context.dispatch, context.followed, command_buffer);                    \
      live.Copy copy;                                                                         \
      LUMA_EVENT(name, LUMA_UNWRAP arguments)                                                 \
      LUMA_FOLLOW(FollowBufferWrite(context, LUMA_UNWRAP arguments); LUMA_TRACE(__VA_ARGS__)) \
      if (context.from_game && Upgrades::convert)                                             \
         return;                                                                              \
      context->functions.name arguments;                                                      \
   }

LUMA_COPY_DETOUR(CmdCopyImage,
   (VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageCopy* regions),
   (command_buffer, source, source_layout, target, target_layout, count, regions), (source, source_layout, target, target_layout, count, regions),
   CopyImage(*context.dispatch, command_buffer, source, source_layout, target, target_layout, {regions, count}),
   RecordCopy(context, command_buffer, "vkCmdCopyImage", CopyKind::Region, ImageHandle{source}, ImageHandle{target}, regions, count))
LUMA_COPY_DETOUR(CmdBlitImage,
   (VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageBlit* regions,
      VkFilter filter),
   (command_buffer, source, source_layout, target, target_layout, count, regions, filter), (source, source_layout, target, target_layout, count, regions), BlitImage(*context.dispatch, command_buffer, source, source_layout, target, target_layout, {regions, count}, filter),
   RecordCopy(context, command_buffer, "vkCmdBlitImage", CopyKind::Region, ImageHandle{source}, ImageHandle{target}, regions, count))
LUMA_COPY_DETOUR(CmdResolveImage,
   (VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageResolve* regions),
   (command_buffer, source, source_layout, target, target_layout, count, regions), (source, source_layout, target, target_layout, count, regions),
   ResolveImage(*context.dispatch, command_buffer, source, source_layout, target, target_layout, {regions, count}),
   RecordCopy(context, command_buffer, "vkCmdResolveImage", CopyKind::Resolve, ImageHandle{source}, ImageHandle{target}, regions, count))
LUMA_COPY_DETOUR(CmdCopyBufferToImage,
   (VkCommandBuffer command_buffer, VkBuffer source, VkImage target, VkImageLayout layout, uint32_t count, const VkBufferImageCopy* regions),
   (command_buffer, source, target, layout, count, regions), (target, layout, count, regions), CopyBufferToImage(*context.dispatch, command_buffer, source, target, layout, {regions, count}),
   RecordCopy(context, command_buffer, "vkCmdCopyBufferToImage", CopyKind::Region, BufferHandle{source}, ImageHandle{target}, regions, count))
LUMA_COPY_DETOUR(CmdCopyImageToBuffer,
   (VkCommandBuffer command_buffer, VkImage source, VkImageLayout layout, VkBuffer target, uint32_t count, const VkBufferImageCopy* regions),
   (command_buffer, source, layout, target, count, regions), (source, layout, count, regions), CopyImageToBuffer(*context.dispatch, command_buffer, source, layout, target, {regions, count}),
   RecordCopy(context, command_buffer, "vkCmdCopyImageToBuffer", CopyKind::Region, ImageHandle{source}, BufferHandle{target}, regions, count))
LUMA_COPY_DETOUR(CmdCopyImage2, (VkCommandBuffer command_buffer, const VkCopyImageInfo2* info), (command_buffer, info), (info), CopyImage(*context.dispatch, command_buffer, *info),
   RecordCopy(context, command_buffer, "vkCmdCopyImage2", CopyKind::Region, ImageHandle{info->srcImage}, ImageHandle{info->dstImage}, info->pRegions, info->regionCount))
LUMA_COPY_DETOUR(CmdBlitImage2, (VkCommandBuffer command_buffer, const VkBlitImageInfo2* info), (command_buffer, info), (info),
   BlitImage(*context.dispatch, command_buffer, *info),
   RecordCopy(context, command_buffer, "vkCmdBlitImage2", CopyKind::Region, ImageHandle{info->srcImage}, ImageHandle{info->dstImage}, info->pRegions, info->regionCount))
LUMA_COPY_DETOUR(CmdResolveImage2, (VkCommandBuffer command_buffer, const VkResolveImageInfo2* info), (command_buffer, info), (info),
   ResolveImage(*context.dispatch, command_buffer, *info),
   RecordCopy(context, command_buffer, "vkCmdResolveImage2", CopyKind::Resolve, ImageHandle{info->srcImage}, ImageHandle{info->dstImage}, info->pRegions, info->regionCount))
LUMA_COPY_DETOUR(CmdCopyBufferToImage2, (VkCommandBuffer command_buffer, const VkCopyBufferToImageInfo2* info), (command_buffer, info), (info),
   CopyBufferToImage(*context.dispatch, command_buffer, *info),
   RecordCopy(context, command_buffer, "vkCmdCopyBufferToImage2", CopyKind::Region, BufferHandle{info->srcBuffer}, ImageHandle{info->dstImage}, info->pRegions, info->regionCount))
LUMA_COPY_DETOUR(CmdCopyImageToBuffer2, (VkCommandBuffer command_buffer, const VkCopyImageToBufferInfo2* info), (command_buffer, info), (info),
   CopyImageToBuffer(*context.dispatch, command_buffer, *info),
   RecordCopy(context, command_buffer, "vkCmdCopyImageToBuffer2", CopyKind::Region, ImageHandle{info->srcImage}, BufferHandle{info->dstBuffer}, info->pRegions, info->regionCount))
#undef LUMA_COPY_DETOUR

// A command that is followed, then passed on. The last argument is what follows it.
#define LUMA_COMMAND_DETOUR(name, parameters, arguments, ...) \
   void VKAPI_CALL Detour##name parameters                    \
   {                                                          \
      LUMA_CONTEXT(command_buffer)                            \
      LUMA_EVENT(name, LUMA_UNWRAP arguments)                 \
      LUMA_FOLLOW(__VA_ARGS__)                                \
      context->functions.name arguments;                      \
   }

// The same with images: `change` gives the call the ones of `live`
#define LUMA_IMAGE_DETOUR(name, parameters, arguments, change, ...)        \
   void VKAPI_CALL Detour##name parameters                                 \
   {                                                                       \
      LUMA_CONTEXT(command_buffer)                                         \
      Live::Call live(context.dispatch, context.followed, command_buffer); \
      live.change;                                                         \
      LUMA_EVENT(name, LUMA_UNWRAP arguments)                              \
      LUMA_FOLLOW(__VA_ARGS__)                                             \
      context->functions.name arguments;                                   \
   }

LUMA_COMMAND_DETOUR(CmdNextSubpass, (VkCommandBuffer command_buffer, VkSubpassContents contents), (command_buffer, contents),
   Vk::OnNextSubpass(*context.dispatch, command_buffer, contents))
LUMA_COMMAND_DETOUR(CmdNextSubpass2, (VkCommandBuffer command_buffer, const VkSubpassBeginInfo* begin, const VkSubpassEndInfo* end), (command_buffer, begin, end),
   Vk::OnNextSubpass(*context.dispatch, command_buffer, begin->contents))

// ---- State ----

LUMA_COMMAND_DETOUR(CmdPushConstants,
   (VkCommandBuffer command_buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* values),
   (command_buffer, layout, stages, offset, size, values),
   LUMA_COUNT(PushConstants, 1)
      Vk::OnPushConstants(*context.dispatch, command_buffer, layout, stages, offset, {static_cast<const std::byte*>(values), size}))
LUMA_COMMAND_DETOUR(CmdPushConstants2, (VkCommandBuffer command_buffer, const VkPushConstantsInfoKHR* info), (command_buffer, info),
   LUMA_COUNT(PushConstants, 1)
      Vk::OnPushConstants(*context.dispatch, command_buffer, info->layout, info->stageFlags, info->offset, {static_cast<const std::byte*>(info->pValues), info->size}))

// One that only sets something of the recorded state, `state` in the last argument
#define LUMA_RECORD_DETOUR(name, parameters, arguments, ...) \
   LUMA_COMMAND_DETOUR(name, parameters, arguments, if (Vk::CommandBuffer* recorded = Vk::FindCommandBuffer(*context.dispatch, command_buffer)) {                             \
         Vk::CommandBuffer::State& state = recorded->state;                                                                     \
         __VA_ARGS__; })

// One that sets a dynamic state, to be run again after a pass of Luma's: `part` of it, `replayed` from what `captured` keeps
#define LUMA_STATE_DETOUR(name, dynamic, part, replayed, captured, parameters, arguments, ...) \
   LUMA_RECORD_DETOUR(name, parameters, arguments, if (context->objects->restores) Vk::SetDynamicState(state, VK_DYNAMIC_STATE_##dynamic, part, LUMA_UNWRAP captured(const DeviceFunctions& functions, VkCommandBuffer cb) { functions.name replayed; }); __VA_ARGS__)
// One that the trace doesn't show
#define LUMA_REPLAY_DETOUR(name, dynamic, type) \
   LUMA_STATE_DETOUR(name, dynamic, 0, (cb, value), ([=]), (VkCommandBuffer command_buffer, type value), (command_buffer, value), )

LUMA_STATE_DETOUR(CmdSetViewport, VIEWPORT, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = KeptRects(viewports, count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkViewport* viewports), (command_buffer, first, count, viewports),
   SetRange(state.viewports, first, count, viewports);
   state.replaced_viewports.bound = false)
LUMA_STATE_DETOUR(CmdSetScissor, SCISSOR, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = KeptRects(scissors, count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkRect2D* scissors), (command_buffer, first, count, scissors),
   SetRange(state.scissors, first, count, scissors);
   state.replaced_scissors.bound = false)
LUMA_STATE_DETOUR(CmdSetViewportWithCount, VIEWPORT_WITH_COUNT, 0, (cb, uint32_t(values.size()), values.data()), ([values = KeptRects(viewports, count)]), (VkCommandBuffer command_buffer, uint32_t count, const VkViewport* viewports), (command_buffer, count, viewports),
   state.viewports.assign(viewports, viewports + count);
   state.replaced_viewports.bound = false)
LUMA_STATE_DETOUR(CmdSetScissorWithCount, SCISSOR_WITH_COUNT, 0, (cb, uint32_t(values.size()), values.data()), ([values = KeptRects(scissors, count)]), (VkCommandBuffer command_buffer, uint32_t count, const VkRect2D* scissors), (command_buffer, count, scissors),
   state.scissors.assign(scissors, scissors + count);
   state.replaced_scissors.bound = false)
LUMA_STATE_DETOUR(CmdSetBlendConstants, BLEND_CONSTANTS, 0, (cb, values.data()), ([values = std::array{constants[0], constants[1], constants[2], constants[3]}]), (VkCommandBuffer command_buffer, const float constants[4]), (command_buffer, constants),
   std::copy_n(constants, 4, state.blend_constants.begin()))
LUMA_STATE_DETOUR(CmdSetStencilReference, STENCIL_REFERENCE, faces, (cb, faces, reference), ([=]), (VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t reference), (command_buffer, faces, reference),
   SetFaces(state, faces, &VkStencilOpState::reference, reference))
LUMA_STATE_DETOUR(CmdSetStencilCompareMask, STENCIL_COMPARE_MASK, faces, (cb, faces, mask), ([=]), (VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask), (command_buffer, faces, mask),
   SetFaces(state, faces, &VkStencilOpState::compareMask, mask))
LUMA_STATE_DETOUR(CmdSetStencilWriteMask, STENCIL_WRITE_MASK, faces, (cb, faces, mask), ([=]), (VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask), (command_buffer, faces, mask),
   SetFaces(state, faces, &VkStencilOpState::writeMask, mask))
LUMA_STATE_DETOUR(CmdSetStencilOp, STENCIL_OP, faces, (cb, faces, fail, pass, depth_fail, compare), ([=]),
   (VkCommandBuffer command_buffer, VkStencilFaceFlags faces, VkStencilOp fail, VkStencilOp pass, VkStencilOp depth_fail, VkCompareOp compare),
   (command_buffer, faces, fail, pass, depth_fail, compare), SetFaces(state, faces, &VkStencilOpState::failOp, fail);
   SetFaces(state, faces, &VkStencilOpState::passOp, pass); SetFaces(state, faces, &VkStencilOpState::depthFailOp, depth_fail);
   SetFaces(state, faces, &VkStencilOpState::compareOp, compare))
LUMA_STATE_DETOUR(CmdSetStencilTestEnable, STENCIL_TEST_ENABLE, 0, (cb, enable), ([=]), (VkCommandBuffer command_buffer, VkBool32 enable), (command_buffer, enable), state.fixed.depth_stencil.stencilTestEnable = enable)
LUMA_STATE_DETOUR(CmdSetDepthTestEnable, DEPTH_TEST_ENABLE, 0, (cb, enable), ([=]), (VkCommandBuffer command_buffer, VkBool32 enable), (command_buffer, enable), state.fixed.depth_stencil.depthTestEnable = enable)
LUMA_STATE_DETOUR(CmdSetDepthWriteEnable, DEPTH_WRITE_ENABLE, 0, (cb, enable), ([=]), (VkCommandBuffer command_buffer, VkBool32 enable), (command_buffer, enable), state.fixed.depth_stencil.depthWriteEnable = enable)
LUMA_STATE_DETOUR(CmdSetDepthCompareOp, DEPTH_COMPARE_OP, 0, (cb, compare), ([=]), (VkCommandBuffer command_buffer, VkCompareOp compare), (command_buffer, compare), state.fixed.depth_stencil.depthCompareOp = compare)
LUMA_STATE_DETOUR(CmdSetDepthBiasEnable, DEPTH_BIAS_ENABLE, 0, (cb, enable), ([=]), (VkCommandBuffer command_buffer, VkBool32 enable), (command_buffer, enable), state.fixed.rasterization.depthBiasEnable = enable)
LUMA_STATE_DETOUR(CmdSetDepthBias, DEPTH_BIAS, 0, (cb, constant, clamp, slope), ([=]), (VkCommandBuffer command_buffer, float constant, float clamp, float slope), (command_buffer, constant, clamp, slope),
   state.fixed.rasterization.depthBiasConstantFactor = constant;
   state.fixed.rasterization.depthBiasSlopeFactor = slope)
LUMA_STATE_DETOUR(CmdSetCullMode, CULL_MODE, 0, (cb, mode), ([=]), (VkCommandBuffer command_buffer, VkCullModeFlags mode), (command_buffer, mode), state.fixed.rasterization.cullMode = mode)
LUMA_STATE_DETOUR(CmdSetFrontFace, FRONT_FACE, 0, (cb, face), ([=]), (VkCommandBuffer command_buffer, VkFrontFace face), (command_buffer, face), state.fixed.rasterization.frontFace = face)
LUMA_STATE_DETOUR(CmdSetPrimitiveTopology, PRIMITIVE_TOPOLOGY, 0, (cb, topology), ([=]), (VkCommandBuffer command_buffer, VkPrimitiveTopology topology), (command_buffer, topology), state.fixed.topology = topology)
LUMA_STATE_DETOUR(CmdSetPolygonModeEXT, POLYGON_MODE_EXT, 0, (cb, mode), ([=]), (VkCommandBuffer command_buffer, VkPolygonMode mode), (command_buffer, mode), state.fixed.rasterization.polygonMode = mode)
LUMA_STATE_DETOUR(CmdSetColorBlendEnableEXT, COLOR_BLEND_ENABLE_EXT, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = std::vector(enables, enables + count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBool32* enables), (command_buffer, first, count, enables),
   SetBlend(state, first, count, [&](Vk::BlendTarget& target, uint32_t i) { target.blendEnable = enables[i]; }))
LUMA_STATE_DETOUR(CmdSetColorWriteMaskEXT, COLOR_WRITE_MASK_EXT, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = std::vector(masks, masks + count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorComponentFlags* masks),
   (command_buffer, first, count, masks), SetBlend(state, first, count, [&](Vk::BlendTarget& target, uint32_t i) { target.colorWriteMask = masks[i]; }))
LUMA_STATE_DETOUR(CmdSetColorBlendEquationEXT, COLOR_BLEND_EQUATION_EXT, GetPart(first, count), (cb, first, uint32_t(values.size()), values.data()), ([ first, values = std::vector(equations, equations + count) ]), (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorBlendEquationEXT* equations),
   (command_buffer, first, count, equations), SetBlend(state, first, count, [&](Vk::BlendTarget& target, uint32_t i) {
      target.srcColorBlendFactor = equations[i].srcColorBlendFactor;
      target.dstColorBlendFactor = equations[i].dstColorBlendFactor;
      target.colorBlendOp = equations[i].colorBlendOp;
      target.srcAlphaBlendFactor = equations[i].srcAlphaBlendFactor;
      target.dstAlphaBlendFactor = equations[i].dstAlphaBlendFactor;
      target.alphaBlendOp = equations[i].alphaBlendOp;
   }))
LUMA_REPLAY_DETOUR(CmdSetLineWidth, LINE_WIDTH, float)
LUMA_REPLAY_DETOUR(CmdSetRasterizerDiscardEnable, RASTERIZER_DISCARD_ENABLE, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetPrimitiveRestartEnable, PRIMITIVE_RESTART_ENABLE, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetDepthBoundsTestEnable, DEPTH_BOUNDS_TEST_ENABLE, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetPatchControlPointsEXT, PATCH_CONTROL_POINTS_EXT, uint32_t)
LUMA_REPLAY_DETOUR(CmdSetLogicOpEXT, LOGIC_OP_EXT, VkLogicOp)
LUMA_REPLAY_DETOUR(CmdSetTessellationDomainOriginEXT, TESSELLATION_DOMAIN_ORIGIN_EXT, VkTessellationDomainOrigin)
LUMA_REPLAY_DETOUR(CmdSetDepthClampEnableEXT, DEPTH_CLAMP_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetRasterizationSamplesEXT, RASTERIZATION_SAMPLES_EXT, VkSampleCountFlagBits)
LUMA_REPLAY_DETOUR(CmdSetAlphaToCoverageEnableEXT, ALPHA_TO_COVERAGE_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetAlphaToOneEnableEXT, ALPHA_TO_ONE_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetLogicOpEnableEXT, LOGIC_OP_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetRasterizationStreamEXT, RASTERIZATION_STREAM_EXT, uint32_t)
LUMA_REPLAY_DETOUR(CmdSetDepthClipEnableEXT, DEPTH_CLIP_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetSampleLocationsEnableEXT, SAMPLE_LOCATIONS_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetProvokingVertexModeEXT, PROVOKING_VERTEX_MODE_EXT, VkProvokingVertexModeEXT)
LUMA_REPLAY_DETOUR(CmdSetLineRasterizationModeEXT, LINE_RASTERIZATION_MODE_EXT, VkLineRasterizationModeEXT)
LUMA_REPLAY_DETOUR(CmdSetLineStippleEnableEXT, LINE_STIPPLE_ENABLE_EXT, VkBool32)
LUMA_REPLAY_DETOUR(CmdSetDepthClipNegativeOneToOneEXT, DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT, VkBool32)
#undef LUMA_REPLAY_DETOUR
LUMA_STATE_DETOUR(CmdSetDepthBounds, DEPTH_BOUNDS, 0, (cb, min, max), ([=]), (VkCommandBuffer command_buffer, float min, float max), (command_buffer, min, max), )
LUMA_STATE_DETOUR(CmdSetSampleMaskEXT, SAMPLE_MASK_EXT, 0, (cb, samples, mask.data()), ([ samples, mask = std::array{values[0], samples > 32 ? values[1] : 0u} ]),
   (VkCommandBuffer command_buffer, VkSampleCountFlagBits samples, const VkSampleMask* values), (command_buffer, samples, values), )
LUMA_STATE_DETOUR(CmdSetSampleLocationsEXT, SAMPLE_LOCATIONS_EXT, 0, (cb, GetAddress(VkSampleLocationsInfoEXT{VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, nullptr, samples, grid, uint32_t(locations.size()), locations.data()})),
   ([ samples = info->sampleLocationsPerPixel, grid = info->sampleLocationGridSize, locations = std::vector(info->pSampleLocations, info->pSampleLocations + info->sampleLocationsCount) ]),
   (VkCommandBuffer command_buffer, const VkSampleLocationsInfoEXT* info), (command_buffer, info), )
LUMA_RECORD_DETOUR(CmdSetDepthBias2EXT, (VkCommandBuffer command_buffer, const VkDepthBiasInfoEXT* info), (command_buffer, info),
   if (context->objects->restores) Vk::SetDynamicState(state, VK_DYNAMIC_STATE_DEPTH_BIAS, 0, KeepDepthBias(*info));
   state.fixed.rasterization.depthBiasConstantFactor = info->depthBiasConstantFactor;
   state.fixed.rasterization.depthBiasSlopeFactor = info->depthBiasSlopeFactor)
LUMA_STATE_DETOUR(CmdSetVertexInputEXT, VERTEX_INPUT_EXT, 0, (cb, uint32_t(kept_bindings.size()), kept_bindings.data(), uint32_t(kept_attributes.size()), kept_attributes.data()),
   ([ kept_bindings = std::vector(bindings, bindings + binding_count), kept_attributes = std::vector(attributes, attributes + attribute_count) ]),
   (VkCommandBuffer command_buffer, uint32_t binding_count, const VkVertexInputBindingDescription2EXT* bindings, uint32_t attribute_count,
      const VkVertexInputAttributeDescription2EXT* attributes),
   (command_buffer, binding_count, bindings, attribute_count, attributes), state.vertex_buffers.clear(); // It has the strides too
   state.vertex_bindings.assign(bindings, bindings + binding_count); state.vertex_attributes.assign(attributes, attributes + attribute_count))
LUMA_RECORD_DETOUR(CmdBindVertexBuffers2,
   (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize* strides),
   (command_buffer, first, count, buffers, offsets, sizes, strides), if (context->objects->restores) Vk::SetVertexBuffers(state, first, {buffers, count}, offsets, sizes, strides);
   MotionVectors::OnBindVertexBuffers(*context.dispatch, command_buffer, first, {buffers, count}, offsets, sizes, strides))
LUMA_RECORD_DETOUR(CmdBindVertexBuffers, (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets),
   (command_buffer, first, count, buffers, offsets), Vk::SetVertexBuffers(state, first, {buffers, count}, offsets, nullptr, nullptr);
   MotionVectors::OnBindVertexBuffers(*context.dispatch, command_buffer, first, {buffers, count}, offsets, nullptr, nullptr))
// For the events and the motion vectors
LUMA_COMMAND_DETOUR(CmdBindIndexBuffer, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType type), (command_buffer, buffer, offset, type),
   MotionVectors::OnBindIndexBuffer(*context.dispatch, command_buffer, buffer, offset, std::nullopt, type))
LUMA_COMMAND_DETOUR(CmdBindIndexBuffer2, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkIndexType type),
   (command_buffer, buffer, offset, size, type), MotionVectors::OnBindIndexBuffer(*context.dispatch, command_buffer, buffer, offset, size, type))

LUMA_IMAGE_DETOUR(CmdPipelineBarrier,
   (VkCommandBuffer command_buffer, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags, uint32_t memory_count, const VkMemoryBarrier* memory,
      uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images),
   (command_buffer, from, to, flags, memory_count, memory, buffer_count, buffers, image_count, images), Barriers(image_count, images),
   Vk::OnBarriers(*context.dispatch, command_buffer, std::span(images, image_count));
   Readbacks::OnBarriers(*context.dispatch, command_buffer, std::span(buffers, buffer_count)))
LUMA_IMAGE_DETOUR(CmdPipelineBarrier2, (VkCommandBuffer command_buffer, const VkDependencyInfo* info), (command_buffer, info), Dependencies(1, info),
   Vk::OnBarriers(*context.dispatch, command_buffer, *info);
   Readbacks::OnBarriers(*context.dispatch, command_buffer, *info))
// What it says happens at the wait
LUMA_IMAGE_DETOUR(CmdSetEvent2, (VkCommandBuffer command_buffer, VkEvent event, const VkDependencyInfo* info), (command_buffer, event, info), Dependencies(1, info, false), )
LUMA_IMAGE_DETOUR(CmdWaitEvents,
   (VkCommandBuffer command_buffer, uint32_t count, const VkEvent* events, VkPipelineStageFlags from, VkPipelineStageFlags to, uint32_t memory_count,
      const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images),
   (command_buffer, count, events, from, to, memory_count, memory, buffer_count, buffers, image_count, images), Barriers(image_count, images),
   Vk::OnBarriers(*context.dispatch, command_buffer, std::span(images, image_count));
   Readbacks::OnBarriers(*context.dispatch, command_buffer, std::span(buffers, buffer_count)))
LUMA_IMAGE_DETOUR(CmdWaitEvents2, (VkCommandBuffer command_buffer, uint32_t count, const VkEvent* events, const VkDependencyInfo* infos), (command_buffer, count, events, infos), Dependencies(count, infos), for (uint32_t i = 0; i < count; i++) {
      Vk::OnBarriers(*context.dispatch, command_buffer, infos[i]);
      Readbacks::OnBarriers(*context.dispatch, command_buffer, infos[i]); })

// The game's heap with Luma's end
#define LUMA_HEAP_DETOUR(name, heap, has_samplers)                                                                                 \
   void VKAPI_CALL Detour##name(VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info)                                     \
   {                                                                                                                               \
      LUMA_CONTEXT(command_buffer)                                                                                                 \
      LUMA_EVENT(name, command_buffer, info)                                                                                       \
      const VkBindHeapInfoEXT bound = context.followed ? HeapTail::Extend(*context.dispatch, HeapTail::Heap::heap, *info) : *info; \
      LUMA_FOLLOW(Vk::OnBindHeap(*context.dispatch, command_buffer, has_samplers, bound))                                          \
      context->functions.name(command_buffer, &bound);                                                                             \
   }
LUMA_HEAP_DETOUR(CmdBindResourceHeapEXT, Resources, false)
LUMA_HEAP_DETOUR(CmdBindSamplerHeapEXT, Samplers, true)
#undef LUMA_HEAP_DETOUR
LUMA_RECORD_DETOUR(CmdBeginQuery, (VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags), (command_buffer, pool, query, flags),
   BeginQuery(state))
LUMA_RECORD_DETOUR(CmdBeginQueryIndexedEXT, (VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags, uint32_t index),
   (command_buffer, pool, query, flags, index), BeginQuery(state))
LUMA_RECORD_DETOUR(CmdBeginConditionalRenderingEXT, (VkCommandBuffer command_buffer, const VkConditionalRenderingBeginInfoEXT* info), (command_buffer, info),
   state.conditional = true;
   state.queries += state.in_pass)
LUMA_RECORD_DETOUR(CmdBeginTransformFeedbackEXT,
   (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets), (command_buffer, first, count, buffers, offsets),
   state.queries += state.in_pass)
LUMA_RECORD_DETOUR(CmdSetRenderingAttachmentLocations, (VkCommandBuffer command_buffer, const VkRenderingAttachmentLocationInfoKHR* info), (command_buffer, info),
   if (state.rendering) state.rendering->locations = KeepLocations(*info))
LUMA_RECORD_DETOUR(CmdSetRenderingInputAttachmentIndices, (VkCommandBuffer command_buffer, const VkRenderingInputAttachmentIndexInfoKHR* info), (command_buffer, info),
   if (state.rendering) state.rendering->input_indices = KeepInputIndices(*info))
#undef LUMA_STATE_DETOUR
#undef LUMA_RECORD_DETOUR

LUMA_AFTER_DETOUR(CmdEndQuery, (VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query), (command_buffer, pool, query), OnEndQuery)
LUMA_AFTER_DETOUR(CmdEndQueryIndexedEXT, (VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, uint32_t index), (command_buffer, pool, query, index), OnEndQuery)
LUMA_AFTER_DETOUR(CmdEndConditionalRenderingEXT, (VkCommandBuffer command_buffer), (command_buffer), OnEndConditional)
LUMA_AFTER_DETOUR(CmdEndTransformFeedbackEXT,
   (VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets), (command_buffer, first, count, buffers, offsets), OnEndQuery)
#undef LUMA_AFTER_DETOUR

// ---- Draws and dispatches ----

// The last argument is the call as the trace shows it. By reference: a std::function with what most of them capture would allocate.
#define LUMA_CALL_DETOUR(name, parameters, arguments, ...)                             \
   void VKAPI_CALL Detour##name parameters                                             \
   {                                                                                   \
      LUMA_CONTEXT(command_buffer)                                                     \
      const auto original = [&] { context->functions.name arguments; };                \
      const Vk::Call call = __VA_ARGS__;                                               \
      if (context.from_game && Upgrades::IsRefused(*context.dispatch, command_buffer)) \
         return;                                                                       \
      if (context.from_game)                                                           \
         Variants::BindLuma(*context.dispatch, command_buffer, call.compute);          \
      if (context.followed)                                                            \
         HandleCall(context, command_buffer, call, std::cref(original));               \
      else                                                                             \
         original();                                                                   \
   }

LUMA_CALL_DETOUR(CmdDraw, (VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance),
   (command_buffer, count, instances, first, first_instance), {.count = count, .instances = instances, .first = first, .first_instance = first_instance})
LUMA_CALL_DETOUR(CmdDrawIndexed,
   (VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, int32_t vertex_offset, uint32_t first_instance),
   (command_buffer, count, instances, first, vertex_offset, first_instance),
   {.indexed = true, .count = count, .instances = instances, .first = first, .base_vertex = vertex_offset, .first_instance = first_instance})
LUMA_CALL_DETOUR(CmdDrawIndirect, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride),
   (command_buffer, buffer, offset, draws, stride), {.indirect = true, .buffer = buffer, .offset = offset, .draws = draws, .stride = stride})
LUMA_CALL_DETOUR(CmdDrawIndexedIndirect, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride),
   (command_buffer, buffer, offset, draws, stride), {.indexed = true, .indirect = true, .buffer = buffer, .offset = offset, .draws = draws, .stride = stride})
LUMA_CALL_DETOUR(CmdDrawIndirectCount,
   (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride),
   (command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride),
   {.indirect = true, .buffer = buffer, .offset = offset, .count_buffer = count_buffer, .count_offset = count_offset, .draws = max_draws, .stride = stride})
LUMA_CALL_DETOUR(CmdDrawIndexedIndirectCount,
   (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride),
   (command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride),
   {.indexed = true, .indirect = true, .buffer = buffer, .offset = offset, .count_buffer = count_buffer, .count_offset = count_offset, .draws = max_draws, .stride = stride})
// One call for the trace, as its draws only differ by their ranges: the first one's
LUMA_CALL_DETOUR(CmdDrawMultiEXT,
   (VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride),
   (command_buffer, draws, infos, instances, first_instance, stride),
   {.count = draws ? infos->vertexCount : 0, .instances = instances, .first = draws ? infos->firstVertex : 0, .first_instance = first_instance, .draws = draws, .stride = stride, .multi_draws = infos})
LUMA_CALL_DETOUR(CmdDrawMultiIndexedEXT,
   (VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawIndexedInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride,
      const int32_t* vertex_offset),
   (command_buffer, draws, infos, instances, first_instance, stride, vertex_offset),
   {.indexed = true,
      .count = draws ? infos->indexCount : 0,
      .instances = instances,
      .first = draws ? infos->firstIndex : 0,
      .base_vertex = vertex_offset ? *vertex_offset : (draws ? infos->vertexOffset : 0),
      .first_instance = first_instance,
      .draws = draws,
      .stride = stride,
      .multi_draws = infos,
      .vertex_offset = vertex_offset})
LUMA_CALL_DETOUR(CmdDrawIndirectByteCountEXT,
   (VkCommandBuffer command_buffer, uint32_t instances, uint32_t first_instance, VkBuffer buffer, VkDeviceSize offset, uint32_t counter_offset, uint32_t stride),
   (command_buffer, instances, first_instance, buffer, offset, counter_offset, stride), {.indirect = true, .instances = instances, .first_instance = first_instance})
LUMA_CALL_DETOUR(CmdDrawMeshTasksEXT, (VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z), (command_buffer, x, y, z), {.groups = {x, y, z}})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectEXT, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride),
   (command_buffer, buffer, offset, draws, stride), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectCountEXT,
   (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride),
   (command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride), {.indirect = true})
LUMA_CALL_DETOUR(CmdDispatch, (VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z), (command_buffer, x, y, z), {.compute = true, .groups = {x, y, z}})
LUMA_CALL_DETOUR(CmdDispatchBase,
   (VkCommandBuffer command_buffer, uint32_t base_x, uint32_t base_y, uint32_t base_z, uint32_t x, uint32_t y, uint32_t z),
   (command_buffer, base_x, base_y, base_z, x, y, z), {.compute = true, .groups = {x, y, z}, .base_groups = {base_x, base_y, base_z}})
LUMA_CALL_DETOUR(CmdDispatchIndirect, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset), (command_buffer, buffer, offset),
   {.compute = true, .indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksNV, (VkCommandBuffer command_buffer, uint32_t count, uint32_t first), (command_buffer, count, first), {.groups = {count, 1, 1}})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectNV, (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride),
   (command_buffer, buffer, offset, draws, stride), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectCountNV,
   (VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride),
   (command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride), {.indirect = true})
// By device address (VK_KHR_device_address_commands)
LUMA_CALL_DETOUR(CmdDrawIndirect2KHR, (VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info), (command_buffer, info), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawIndexedIndirect2KHR, (VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info), (command_buffer, info), {.indexed = true, .indirect = true})
LUMA_CALL_DETOUR(CmdDrawIndirectCount2KHR, (VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info), (command_buffer, info), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawIndexedIndirectCount2KHR, (VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info), (command_buffer, info),
   {.indexed = true, .indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirect2EXT, (VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info), (command_buffer, info), {.indirect = true})
LUMA_CALL_DETOUR(CmdDrawMeshTasksIndirectCount2EXT, (VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info), (command_buffer, info), {.indirect = true})
LUMA_CALL_DETOUR(CmdDispatchIndirect2KHR, (VkCommandBuffer command_buffer, const VkDispatchIndirect2InfoKHR* info), (command_buffer, info), {.compute = true, .indirect = true})
#undef LUMA_CALL_DETOUR

// As LUMA_COMMAND_DETOUR
#define LUMA_RAYS_DETOUR(name, parameters, arguments, ...)                          \
   void VKAPI_CALL Detour##name parameters                                          \
   {                                                                                \
      LUMA_CONTEXT(command_buffer)                                                  \
      LUMA_EVENT(name, LUMA_UNWRAP arguments)                                       \
      LUMA_FOLLOW(__VA_ARGS__)                                                      \
      RunRays(context, command_buffer, [&] { context->functions.name arguments; }); \
   }

LUMA_RAYS_DETOUR(CmdTraceRaysKHR,
   (VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit,
      const VkStridedDeviceAddressRegionKHR* callable, uint32_t width, uint32_t height, uint32_t depth),
   (command_buffer, raygen, miss, hit, callable, width, height, depth),
   LUMA_TRACE(Trace::Vulkan::RecordTraceRays(*context.dispatch, command_buffer, "vkCmdTraceRaysKHR", {width, height, depth}, false)))
LUMA_RAYS_DETOUR(CmdTraceRaysIndirectKHR,
   (VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit,
      const VkStridedDeviceAddressRegionKHR* callable, VkDeviceAddress size),
   (command_buffer, raygen, miss, hit, callable, size), LUMA_TRACE(Trace::Vulkan::RecordTraceRays(*context.dispatch, command_buffer, "vkCmdTraceRaysIndirectKHR", {}, true)))
LUMA_RAYS_DETOUR(CmdTraceRaysIndirect2KHR, (VkCommandBuffer command_buffer, VkDeviceAddress arguments), (command_buffer, arguments),
   LUMA_TRACE(Trace::Vulkan::RecordTraceRays(*context.dispatch, command_buffer, "vkCmdTraceRaysIndirect2KHR", {}, true)))

#undef LUMA_RAYS_DETOUR

// ---- Copies of buffers, and clears ----

LUMA_COMMAND_DETOUR(CmdCopyBuffer, (VkCommandBuffer command_buffer, VkBuffer source, VkBuffer target, uint32_t count, const VkBufferCopy* regions),
   (command_buffer, source, target, count, regions), Vk::OnCopyToBuffer(*context.dispatch, command_buffer, source, target, std::span(regions, count));
   LUMA_TRACE(RecordCopy(context, command_buffer, "vkCmdCopyBuffer", CopyKind::BufferRegion, BufferHandle{source}, BufferHandle{target}, regions, count)))
LUMA_COMMAND_DETOUR(CmdCopyBuffer2, (VkCommandBuffer command_buffer, const VkCopyBufferInfo2* info), (command_buffer, info),
   Vk::OnCopyToBuffer(*context.dispatch, command_buffer, info->srcBuffer, info->dstBuffer, std::span(info->pRegions, info->regionCount));
   LUMA_TRACE(RecordCopy(context, command_buffer, "vkCmdCopyBuffer2", CopyKind::BufferRegion, BufferHandle{info->srcBuffer}, BufferHandle{info->dstBuffer}, info->pRegions, info->regionCount)))
LUMA_COMMAND_DETOUR(CmdUpdateBuffer, (VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize size, const void* data),
   (command_buffer, target, offset, size, data), Vk::OnWriteBuffer(*context.dispatch, command_buffer, target, offset, size);
   LUMA_TRACE(Trace::Vulkan::RecordBufferUpdate(*context.dispatch, command_buffer, target, offset, size)))
LUMA_COMMAND_DETOUR(CmdFillBuffer, (VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize size, uint32_t data),
   (command_buffer, target, offset, size, data), size = HeapTail::GetSizeToFill(*context.dispatch, target, offset, size);
   Vk::OnWriteBuffer(*context.dispatch, command_buffer, target, offset, size);
   LUMA_TRACE(RecordClear(context, command_buffer, "vkCmdFillBuffer", BufferHandle{target}, {})))

LUMA_IMAGE_DETOUR(CmdClearColorImage,
   (VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearColorValue* color, uint32_t count, const VkImageSubresourceRange* ranges),
   (command_buffer, image, layout, color, count, ranges), Clear(image, layout, count, ranges),
   LUMA_TRACE(RecordClear(context, command_buffer, "vkCmdClearColorImage", ImageHandle{image}, {color->float32[0], color->float32[1], color->float32[2], color->float32[3]})))
LUMA_IMAGE_DETOUR(CmdClearDepthStencilImage,
   (VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value, uint32_t count, const VkImageSubresourceRange* ranges),
   (command_buffer, image, layout, value, count, ranges), Clear(image, layout, count, ranges),
   LUMA_TRACE(RecordClear(context, command_buffer, "vkCmdClearDepthStencilImage", ImageHandle{image}, {value->depth, float(value->stencil), 0.f, 0.f})))
#undef LUMA_COMMAND_DETOUR
#undef LUMA_IMAGE_DETOUR

void VKAPI_CALL DetourCmdClearAttachments(VkCommandBuffer command_buffer, uint32_t count, const VkClearAttachment* attachments, uint32_t rect_count, const VkClearRect* rects)
{
   LUMA_CONTEXT(command_buffer)
   LUMA_EVENT(CmdClearAttachments, command_buffer, count, attachments, rect_count, rects)
   LUMA_FOLLOW(LUMA_TRACE(if (Vk::CommandBuffer* recorded = Vk::FindCommandBuffer(*context.dispatch, command_buffer)) Trace::Vulkan::GetRecording(*recorded).writes++; RecordAttachmentClears(context, command_buffer, {attachments, count})))
   const std::optional<std::vector<VkClearRect>> scaled = context.from_game ? Upgrades::RescaleClears(*context.dispatch, command_buffer, {rects, rect_count}) : std::nullopt;
   if (!scaled)
      context->functions.CmdClearAttachments(command_buffer, count, attachments, rect_count, rects);
   else if (!scaled->empty())
      context->functions.CmdClearAttachments(command_buffer, count, attachments, uint32_t(scaled->size()), scaled->data());
}

#undef LUMA_UNWRAP
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
