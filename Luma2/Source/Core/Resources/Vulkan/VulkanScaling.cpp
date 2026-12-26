#include "Resources/Vulkan/VulkanScaling.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Resources {
namespace Scaling {
namespace Vulkan {
namespace {
using Tracking::Vulkan::CommandBuffer;
using Tracking::Vulkan::Pipeline;
using Tracking::Vulkan::ReplacedRects;
using Utils::Vulkan::FindInChain;

// The size the draws of the window cover, none outside of it or without the mode
std::optional<VkExtent2D> GetActiveSize(const DeviceDispatch& dispatch)
{
   if (GetOptions().mode != Mode::ViewportsOnly || !IsEnabled() || !IsActiveOnCurrentThread(dispatch.device))
      return std::nullopt;
   const Math::uint2 size = GetTargetResolution(dispatch.device);
   return size.x > 0 && size.y > 0 ? std::optional(VkExtent2D{size.x, size.y}) : std::nullopt;
}

VkExtent2D GetSize(const Tracking::Vulkan::ImageView& view)
{
   return {Upgrade::GetMipSize(view.image->extent.width, view.range.baseMipLevel), Upgrade::GetMipSize(view.image->extent.height, view.range.baseMipLevel)};
}

bool Covers(const VkRect2D& area, VkExtent2D size)
{
   return area.offset.x <= 0 && area.offset.y <= 0 && int64_t(area.offset.x) + area.extent.width >= size.width && int64_t(area.offset.y) + area.extent.height >= size.height;
}

void WarnOnce(std::atomic<bool>& warned, std::string_view why)
{
   if (!warned.exchange(true, std::memory_order_relaxed))
      Log::Warning("Vulkan: draws that should cover the target resolution keep the game's viewport: {}", why);
}

bool IsDynamic(const Pipeline& pipeline, VkDynamicState state)
{
   return std::ranges::contains(pipeline.dynamic, state);
}

enum class SetBy : uint8_t
{
   Pipeline, // Fixed, it can't be changed
   Command,
   CommandWithCount,
};

// `fixed`: the pipeline's own, dynamic only for Luma when it was made so
SetBy GetSetBy(const Pipeline& pipeline, bool fixed, VkDynamicState state, VkDynamicState with_count)
{
   // Shader objects have no other
   if (pipeline.handle == VK_NULL_HANDLE || IsDynamic(pipeline, with_count))
      return SetBy::CommandWithCount;
   return IsDynamic(pipeline, state) || (fixed && pipeline.has_dynamic_rects) ? SetBy::Command : SetBy::Pipeline;
}

SetBy GetViewportsSetBy(const Pipeline& pipeline)
{
   return GetSetBy(pipeline, !pipeline.viewports.empty(), VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT);
}

SetBy GetScissorsSetBy(const Pipeline& pipeline)
{
   return GetSetBy(pipeline, !pipeline.scissors.empty(), VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT);
}

// `scaled`: in place of the pipeline's `fixed` ones or of the `game`'s dynamic ones, if there are any
template <typename Rect, typename Set, typename SetWithCount>
void Bind(VkCommandBuffer command_buffer, ReplacedRects<Rect>& replaced, SetBy set_by, std::span<const Rect> scaled, const std::vector<Rect>& fixed, const std::vector<Rect>& game,
   Set&& set, SetWithCount&& set_with_count)
{
   if (set_by == SetBy::Pipeline)
      return;
   const bool with_count = set_by == SetBy::CommandWithCount;
   const std::span<const Rect> wanted = !scaled.empty() ? scaled : fixed.empty() ? std::span<const Rect>(game)
                                                                                 : std::span<const Rect>(fixed);
   const bool is_game = scaled.empty() && fixed.empty();
   if (wanted.empty() || (is_game && !replaced.over_game))
      return;
   if (!is_game && replaced.bound && replaced.with_count == with_count && replaced.rects.size() == wanted.size() &&
      std::memcmp(replaced.rects.data(), wanted.data(), wanted.size_bytes()) == 0)
      return;
   if (with_count)
      set_with_count(command_buffer, uint32_t(wanted.size()), wanted.data());
   else
      set(command_buffer, 0, uint32_t(wanted.size()), wanted.data());
   replaced.bound = replaced.over_game = !is_game;
   replaced.with_count = with_count;
   if (!is_game)
      replaced.rects.assign(wanted.begin(), wanted.end());
}

// What a draw is to cover in the window, none for the game's own viewports
std::optional<VkExtent2D> GetCoveredSize(const DeviceDispatch& dispatch, const CommandBuffer::State& state)
{
   const std::optional<VkExtent2D> size = GetActiveSize(dispatch);
   if (!size)
      return std::nullopt;
   const Tracking::Vulkan::ImageView* target = state.targets.colors.empty() ? nullptr : state.targets.colors.front().view.get();
   static std::atomic<bool> warned_secondary = false, warned_area = false;
   constexpr std::string_view SECONDARY = "a secondary command buffer doesn't tell its pass's render area";
   if (!target && state.inherited_pass)
      WarnOnce(warned_secondary, SECONDARY);
   if (!target || !target->image || GetSize(*target).width != size->width || GetSize(*target).height != size->height)
      return std::nullopt;
   // Drawing outside of the render area is undefined
   if (!state.render_area || !Covers(*state.render_area, *size))
   {
      if (state.inherited_pass)
         WarnOnce(warned_secondary, SECONDARY);
      else
         WarnOnce(warned_area, "their pass began with a smaller render area, before the scaling or with extensions");
      return std::nullopt;
   }
   return size;
}

bool Matches(bool (*should)(uint32_t shader_hash), const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute)
{
   const CommandBuffer* recorded = Tracking::Vulkan::FindCommandBuffer(dispatch, command_buffer);
   const Pipeline* pipeline = recorded ? recorded->state.pipelines[compute].get() : nullptr;
   const Shaders::Database::Shader* shader = pipeline ? pipeline->shaders[size_t(compute ? ShaderStage::Compute : ShaderStage::Pixel)] : nullptr;
   return shader && should(shader->hash);
}
} // namespace

bool ScalesViewports()
{
   return GetOptions().mode == Mode::ViewportsOnly || ResizesImages();
}

bool ResizesImages()
{
   // The first pipelines are made by it, and so stays what the rules can ask for
   static const bool resizes = GetOptions().mode == Mode::ResourcesAndViewports || !Upgrade::GetRules().custom_dimensions.empty();
   return resizes;
}

VkRect2D Rescale(const VkRect2D& rect, Math::float2 scale)
{
   // Some games leave the scissor as large as it can be
   constexpr int64_t LARGEST = 32768;
   const auto clamp = [&](int64_t edge) { return int32_t(std::clamp<int64_t>(edge, 0, LARGEST)); };
   const Rect scaled = RescaleRect({clamp(rect.offset.x), clamp(rect.offset.y), clamp(int64_t(rect.offset.x) + rect.extent.width), clamp(int64_t(rect.offset.y) + rect.extent.height)}, scale);
   return {{scaled.left, scaled.top}, {uint32_t(scaled.right - scaled.left), uint32_t(scaled.bottom - scaled.top)}};
}

VkViewport Rescale(const VkViewport& viewport, Math::float2 scale)
{
   const bool flipped = viewport.height < 0.f;
   const Viewport scaled = RescaleViewport({viewport.x, flipped ? viewport.y + viewport.height : viewport.y, viewport.width, std::abs(viewport.height), viewport.minDepth, viewport.maxDepth}, scale);
   // One without a width isn't valid
   const float width = viewport.width > 0.f ? std::max(scaled.width, 1.f) : scaled.width;
   return {scaled.x, flipped ? scaled.y + scaled.height : scaled.y, width, flipped ? -scaled.height : scaled.height, viewport.minDepth, viewport.maxDepth};
}

ScaledRects GetScaledRects(const DeviceDispatch& dispatch, const CommandBuffer& command_buffer)
{
   ScaledRects scaled;
   const CommandBuffer::State& state = command_buffer.state;
   const Pipeline* pipeline = state.pipelines[VK_PIPELINE_BIND_POINT_GRAPHICS].get();
   if (!pipeline)
      return scaled;
   const std::optional<VkExtent2D> size = GetCoveredSize(dispatch, state);
   const Math::float2 scale = Upgrade::Vulkan::GetPassScale(dispatch, command_buffer.handle);
   const bool resized = scale != Math::float2{1.f, 1.f};
   if (!size && !resized)
      return scaled;

   const Options& options = GetOptions();
   const bool viewports_fixed = GetViewportsSetBy(*pipeline) == SetBy::Pipeline, scissors_fixed = GetScissorsSetBy(*pipeline) == SetBy::Pipeline;
   static std::atomic<bool> warned_fixed = false;
   if (resized && (viewports_fixed || scissors_fixed))
      WarnOnce(warned_fixed, "a pipeline that draws to a resized image has them fixed");
   const std::vector<VkViewport>& viewports = pipeline->viewports.empty() ? state.viewports : pipeline->viewports;
   if ((resized || options.scale_viewports) && !viewports_fixed)
   {
      for (const VkViewport& game : std::span(viewports).first(std::min<size_t>(viewports.size(), MAX_RECTS)))
      {
         VkViewport& changed = scaled.viewports[scaled.viewport_count++];
         changed = Rescale(game, scale);
         if (!size || !options.scale_viewports)
            continue;
         // Upside down as the game's, and with its depth range: a reversed one can be here instead of in the projection
         const auto width = float(size->width), height = float(size->height);
         changed = {0.f, 0.f, width, height, game.minDepth, game.maxDepth};
         if (game.height < 0.f)
            changed = {0.f, height, width, -height, game.minDepth, game.maxDepth};
      }
      if (std::memcmp(scaled.viewports.data(), viewports.data(), scaled.viewport_count * sizeof(VkViewport)) == 0)
         scaled.viewport_count = 0;
   }
   const std::vector<VkRect2D>& scissors = pipeline->scissors.empty() ? state.scissors : pipeline->scissors;
   if ((resized || options.scale_scissors) && !scissors_fixed)
   {
      for (const VkRect2D& game : std::span(scissors).first(std::min<size_t>(scissors.size(), MAX_RECTS)))
         scaled.scissors[scaled.scissor_count++] = size && options.scale_scissors ? VkRect2D{{0, 0}, *size} : Rescale(game, scale);
      if (std::memcmp(scaled.scissors.data(), scissors.data(), scaled.scissor_count * sizeof(VkRect2D)) == 0)
         scaled.scissor_count = 0;
   }
   return scaled;
}

PipelineRequest::PipelineRequest(bool followed, uint32_t count, const VkGraphicsPipelineCreateInfo* game)
    : game(game)
{
   if (!followed || (!ScalesViewports() && !Effects::MotionVectors::Vulkan::IsConfigured()))
      return;
   for (uint32_t i = 0; i < count; i++)
   {
      const VkGraphicsPipelineCreateInfo& info = game[i];
      // The pointers of the parts it doesn't have may be garbage
      const auto* library = FindInChain<VkGraphicsPipelineLibraryCreateInfoEXT>(info.pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT);
      const auto* libraries = FindInChain<VkPipelineLibraryCreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
      if (library ? (library->flags & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) == 0 : libraries && libraries->libraryCount > 0)
         continue;
      // Generated commands can switch between those, which must all have the same dynamic states
      const auto* flags = FindInChain<VkPipelineCreateFlags2CreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR);
      if (flags ? (flags->flags & (VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT | VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_NV)) != 0
                : (info.flags & VK_PIPELINE_CREATE_INDIRECT_BINDABLE_BIT_NV) != 0)
         continue;
      std::vector<VkDynamicState> states;
      if (info.pDynamicState)
         states.assign(info.pDynamicState->pDynamicStates, info.pDynamicState->pDynamicStates + info.pDynamicState->dynamicStateCount);
      const auto has = [&](VkDynamicState state) { return std::ranges::contains(states, state); };
      // Without rasterization the viewports are ignored
      if (!info.pViewportState || (info.pRasterizationState && info.pRasterizationState->rasterizerDiscardEnable && !has(VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE)))
         continue;
      const bool viewports = !has(VK_DYNAMIC_STATE_VIEWPORT) && !has(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT) && info.pViewportState->pViewports;
      const bool scissors = !has(VK_DYNAMIC_STATE_SCISSOR) && !has(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT) && info.pViewportState->pScissors;
      if (!viewports && !scissors)
         continue;
      if (viewports)
         states.push_back(VK_DYNAMIC_STATE_VIEWPORT);
      if (scissors)
         states.push_back(VK_DYNAMIC_STATE_SCISSOR);
      if (infos.empty())
      {
         infos.assign(game, game + count);
         dynamic.resize(count);
      }
      Dynamic& made = dynamic[i];
      made.info = info.pDynamicState ? *info.pDynamicState : VkPipelineDynamicStateCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      made.states = std::move(states);
      made.info.dynamicStateCount = uint32_t(made.states.size());
      made.info.pDynamicStates = made.states.data();
      infos[i].pDynamicState = &made.info;
   }
}

void PipelineRequest::Refuse()
{
   infos.clear();
   static std::atomic<bool> warned = false;
   WarnOnce(warned, "the driver refused a pipeline with its viewport dynamic, it's created as the game asked");
}

void GrowRenderArea(const DeviceDispatch& dispatch, VkRenderPassBeginInfo& info)
{
   const std::optional<VkExtent2D> size = GetActiveSize(dispatch);
   if (!size || Covers(info.renderArea, *size))
      return;
   for (auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
   {
      if (chain->sType != VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO)
         return; // Areas of their own
   }
   // Its attachments are at least as large
   const std::shared_ptr<const Tracking::Vulkan::Framebuffer> framebuffer = dispatch.objects->framebuffers.Find(info.framebuffer);
   if (framebuffer && framebuffer->size.width == size->width && framebuffer->size.height == size->height)
      info.renderArea = {{0, 0}, *size};
}

void GrowRenderArea(const DeviceDispatch& dispatch, VkRenderingInfo& info)
{
   const std::optional<VkExtent2D> size = GetActiveSize(dispatch);
   // The parts of a suspended one must have the same
   if (!size || Covers(info.renderArea, *size) || info.pNext || info.colorAttachmentCount == 0 || (info.flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT)))
      return;
   const auto fits = [&](VkImageView handle, bool exactly) {
      const std::shared_ptr<const Tracking::Vulkan::ImageView> view = dispatch.objects->image_views.Find(handle);
      if (!view || !view->image)
         return false;
      const VkExtent2D found = GetSize(*view);
      return exactly ? found.width == size->width && found.height == size->height : found.width >= size->width && found.height >= size->height;
   };
   const auto attachment_fits = [&](const VkRenderingAttachmentInfo& attachment) {
      return attachment.imageView == VK_NULL_HANDLE ||
         (fits(attachment.imageView, false) && (attachment.resolveMode == VK_RESOLVE_MODE_NONE || attachment.resolveImageView == VK_NULL_HANDLE || fits(attachment.resolveImageView, false)));
   };
   if (fits(info.pColorAttachments[0].imageView, true) && std::ranges::all_of(std::span(info.pColorAttachments, info.colorAttachmentCount), attachment_fits) &&
      (!info.pDepthAttachment || attachment_fits(*info.pDepthAttachment)) && (!info.pStencilAttachment || attachment_fits(*info.pStencilAttachment)))
      info.renderArea = {{0, 0}, *size};
}

void BeforeCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute)
{
   if (GetOptions().mode == Mode::None || !IsEnabled())
      return;
   if (!GetOptions().deactivate_at_hashes.empty() && Matches(&ShouldDeactivateAt, dispatch, command_buffer, compute))
      End(dispatch.device);
   CommandBuffer* recorded = Tracking::Vulkan::FindCommandBuffer(dispatch, command_buffer);
   if (recorded)
      recorded->state.scaling_overlap = CheckCrossThreadOverlap(dispatch.device);
}

void AfterCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute)
{
   if (IsEnabled() && !GetOptions().activate_after_hashes.empty() && Matches(&ShouldActivateAfter, dispatch, command_buffer, compute))
      Begin(dispatch.device);
}

void BindRects(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   CommandBuffer* recorded = Tracking::Vulkan::FindCommandBuffer(dispatch, command_buffer);
   const Pipeline* pipeline = recorded ? recorded->state.pipelines[VK_PIPELINE_BIND_POINT_GRAPHICS].get() : nullptr;
   if (!pipeline || recorded->state.inherits_rects)
      return;
   CommandBuffer::State& state = recorded->state;
   ScaledRects scaled = GetScaledRects(dispatch, *recorded);
   if (scaled.viewport_count > 0)
      CountViewportRescale();
   if (scaled.scissor_count > 0)
      CountScissorRescale();
   if (const Math::float2 jitter = Effects::MotionVectors::Vulkan::GetJitter(*recorded); jitter != Math::float2())
   {
      if (scaled.viewport_count == 0)
      {
         const std::vector<VkViewport>& game = pipeline->viewports.empty() ? state.viewports : pipeline->viewports;
         scaled.viewport_count = uint32_t(std::min<size_t>(game.size(), MAX_RECTS));
         std::copy_n(game.begin(), scaled.viewport_count, scaled.viewports.begin());
      }
      for (VkViewport& viewport : std::span(scaled.viewports).first(scaled.viewport_count))
      {
         viewport.x += jitter.x;
         viewport.y += jitter.y;
      }
   }
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch.functions;
   Bind(command_buffer, state.replaced_viewports, GetViewportsSetBy(*pipeline), std::span(std::as_const(scaled.viewports)).first(scaled.viewport_count), pipeline->viewports, state.viewports,
      functions.CmdSetViewport, functions.CmdSetViewportWithCount);
   Bind(command_buffer, state.replaced_scissors, GetScissorsSetBy(*pipeline), std::span(std::as_const(scaled.scissors)).first(scaled.scissor_count), pipeline->scissors, state.scissors,
      functions.CmdSetScissor, functions.CmdSetScissorWithCount);
}

BoundRects GetBoundRects(const CommandBuffer::State& state)
{
   const Pipeline* pipeline = state.pipelines[VK_PIPELINE_BIND_POINT_GRAPHICS].get();
   if (!pipeline)
      return {};
   const auto find = []<typename Rect>(const ReplacedRects<Rect>& replaced, SetBy set_by, const std::vector<Rect>& fixed, const std::vector<Rect>& game) -> std::span<const Rect> {
      if (set_by != SetBy::Pipeline && replaced.over_game)
         return replaced.rects;
      return fixed.empty() ? game : fixed;
   };
   return {find(state.replaced_viewports, GetViewportsSetBy(*pipeline), pipeline->viewports, state.viewports),
      find(state.replaced_scissors, GetScissorsSetBy(*pipeline), pipeline->scissors, state.scissors)};
}
} // namespace Vulkan

std::optional<VkViewport> GetViewport(VkCommandBuffer command_buffer, uint32_t index)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = IsNeeded() ? Hooks::Vulkan::FindDevice(command_buffer) : nullptr;
   const Tracking::Vulkan::CommandBuffer* recorded = dispatch && dispatch->objects ? Tracking::Vulkan::FindCommandBuffer(*dispatch, command_buffer) : nullptr;
   if (!recorded)
      return std::nullopt;
   const Tracking::Vulkan::Pipeline* pipeline = recorded->state.pipelines[VK_PIPELINE_BIND_POINT_GRAPHICS].get();
   const std::vector<VkViewport>& viewports = pipeline && !pipeline->viewports.empty() ? pipeline->viewports : recorded->state.viewports;
   return index < viewports.size() ? std::optional(viewports[index]) : std::nullopt;
}
} // namespace Scaling
} // namespace Resources
} // namespace Luma
