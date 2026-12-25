#include "Tracking/Vulkan/VulkanPasses.hpp"

#include <algorithm>
#include <format>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <utility>

#include "Game/GameRegistry.hpp"
#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#endif
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Tracking {
namespace Vulkan {
namespace {
constexpr VkAccessFlags ANY_ACCESS = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

template <typename Visitor>
void VisitAttachments(const RenderPass::Subpass& subpass, Visitor&& visit)
{
   for (const auto* references : {&subpass.inputs, &subpass.colors, &subpass.resolves})
      std::ranges::for_each(*references, visit);
   if (subpass.depth)
      visit(*subpass.depth);
}

// The layout each attachment has in the last subpass that uses it, UNDEFINED for one that none does
std::vector<VkImageLayout> GetLastLayouts(const RenderPass& render_pass)
{
   std::vector<VkImageLayout> layouts(render_pass.attachments.size(), VK_IMAGE_LAYOUT_UNDEFINED);
   for (const RenderPass::Subpass& subpass : render_pass.subpasses)
   {
      VisitAttachments(subpass, [&](const VkAttachmentReference& reference) {
         if (reference.attachment < layouts.size())
            layouts[reference.attachment] = reference.layout;
      });
   }
   return layouts;
}

// The aspects of a depth stencil attachment that nothing can write in the layout
VkImageAspectFlags GetReadOnlyAspects(VkImageLayout layout)
{
   switch (layout)
   {
   case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
   case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
   case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
   case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL: return VK_IMAGE_ASPECT_DEPTH_BIT;
   case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
   case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL: return VK_IMAGE_ASPECT_STENCIL_BIT;
   default: return 0;
   }
}

// Those of each attachment that no subpass can write
std::vector<VkImageAspectFlags> GetReadOnlyAspects(const RenderPass& render_pass)
{
   std::vector<VkImageAspectFlags> aspects(render_pass.attachments.size(), VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
   const auto limit = [&](const VkAttachmentReference& reference, VkImageAspectFlags read_only) {
      if (reference.attachment < aspects.size())
         aspects[reference.attachment] &= read_only;
   };
   for (const RenderPass::Subpass& subpass : render_pass.subpasses)
   {
      for (const auto* references : {&subpass.colors, &subpass.resolves})
      {
         for (const VkAttachmentReference& reference : *references)
            limit(reference, 0);
      }
      if (subpass.depth)
         limit(*subpass.depth, GetReadOnlyAspects(subpass.depth->layout));
   }
   return aspects;
}

// One that keeps the contents for the next part. NONE does where nothing writes them, and a store would be a write that the game doesn't synchronize.
VkAttachmentStoreOp GetStoreOp(VkAttachmentLoadOp load, VkAttachmentStoreOp store, bool read_only)
{
   const bool writes = !read_only || (load != VK_ATTACHMENT_LOAD_OP_LOAD && load != VK_ATTACHMENT_LOAD_OP_NONE_KHR);
   return store == VK_ATTACHMENT_STORE_OP_NONE && !writes ? store : VK_ATTACHMENT_STORE_OP_STORE;
}

// Why the images can't be left in the layouts the game expects after the pass, empty if they can
std::string_view FindAttachmentProblem(const RenderPass& render_pass, std::span<const std::shared_ptr<const ImageView>> views)
{
   const std::vector<VkImageLayout> layouts = GetLastLayouts(render_pass);
   if (views.size() < layouts.size())
      return "it has fewer images than attachments";
   for (size_t i = 0; i < layouts.size(); i++)
   {
      if (layouts[i] != VK_IMAGE_LAYOUT_UNDEFINED && (!views[i] || !views[i]->image))
         return "Luma doesn't know the image of one of its attachments";
   }
   // The transition at the end of one would be the other's too
   if (std::ranges::count_if(render_pass.attachments, [](const VkAttachmentDescription& attachment) { return (attachment.flags & VK_ATTACHMENT_DESCRIPTION_MAY_ALIAS_BIT) != 0; }) > 1)
      return "its attachments may share memory";
   return {};
}

// A pass with several subpasses is ended by going through the ones left, and begun again by going through the ones before: nothing may
// happen in them, nor may they lose an attachment
std::string_view FindSubpassProblem(const RenderPass& render_pass)
{
   if (render_pass.subpasses.size() == 1)
      return {};
   std::vector<bool> used(render_pass.attachments.size());
   for (const RenderPass::Subpass& subpass : render_pass.subpasses)
   {
      if (std::ranges::any_of(subpass.resolves, [](const VkAttachmentReference& resolve) { return resolve.attachment != VK_ATTACHMENT_UNUSED; }))
         return "it has several subpasses and resolves in one of them";
      std::vector<bool> kept(used.size());
      VisitAttachments(subpass, [&](const VkAttachmentReference& reference) {
         if (reference.attachment < used.size())
            used[reference.attachment] = kept[reference.attachment] = true;
      });
      for (const uint32_t preserved : subpass.preserved)
      {
         if (preserved < kept.size())
            kept[preserved] = true;
      }
      for (size_t i = 0; i < used.size(); i++)
      {
         if (used[i] && !kept[i])
            return "one of its subpasses doesn't preserve an attachment of an earlier one";
      }
   }
   return {};
}

// The game's render pass, keeping its attachments' contents and layouts at its end. `resumed` ones also start from them.
VkRenderPass CreatePass(const DeviceDispatch& dispatch, const RenderPass& render_pass, bool resumed)
{
   const std::vector<VkImageLayout> layouts = GetLastLayouts(render_pass);
   const std::vector<VkImageAspectFlags> read_only = GetReadOnlyAspects(render_pass);
   std::vector<VkAttachmentDescription> attachments = render_pass.attachments;
   for (size_t i = 0; i < attachments.size(); i++)
   {
      VkAttachmentDescription& attachment = attachments[i];
      attachment.storeOp = GetStoreOp(attachment.loadOp, attachment.storeOp, (read_only[i] & VK_IMAGE_ASPECT_DEPTH_BIT) != 0);
      attachment.stencilStoreOp = GetStoreOp(attachment.stencilLoadOp, attachment.stencilStoreOp, (read_only[i] & VK_IMAGE_ASPECT_STENCIL_BIT) != 0);
      if (layouts[i] != VK_IMAGE_LAYOUT_UNDEFINED)
         attachment.finalLayout = layouts[i];
      if (resumed)
      {
         attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
         attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
         attachment.initialLayout = attachment.finalLayout;
      }
   }
   std::vector<VkSubpassDescription> subpasses;
   for (const RenderPass::Subpass& subpass : render_pass.subpasses)
   {
      subpasses.push_back({
         .flags = subpass.flags,
         .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
         .inputAttachmentCount = uint32_t(subpass.inputs.size()),
         .pInputAttachments = subpass.inputs.data(),
         .colorAttachmentCount = uint32_t(subpass.colors.size()),
         .pColorAttachments = subpass.colors.data(),
         .pResolveAttachments = subpass.resolves.empty() ? nullptr : subpass.resolves.data(),
         .pDepthStencilAttachment = subpass.depth ? &*subpass.depth : nullptr,
         .preserveAttachmentCount = uint32_t(subpass.preserved.size()),
         .pPreserveAttachments = subpass.preserved.data(),
      });
   }
   const VkRenderPassInputAttachmentAspectCreateInfo aspects = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO,
      .aspectReferenceCount = uint32_t(render_pass.input_aspects.size()),
      .pAspectReferences = render_pass.input_aspects.data()};
   const VkRenderPassCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .pNext = render_pass.input_aspects.empty() ? nullptr : &aspects,
      .attachmentCount = uint32_t(attachments.size()),
      .pAttachments = attachments.data(),
      .subpassCount = uint32_t(subpasses.size()),
      .pSubpasses = subpasses.data(),
      .dependencyCount = uint32_t(render_pass.dependencies.size()),
      .pDependencies = render_pass.dependencies.data(),
   };
   VkRenderPass created = VK_NULL_HANDLE;
   return dispatch.functions.CreateRenderPass(dispatch.device, &info, nullptr, &created) == VK_SUCCESS ? created : VK_NULL_HANDLE;
}
} // namespace

bool HasEvents(const Objects& objects, const RenderPass* render_pass)
{
#if DEVELOPMENT
   if (Trace::Readback::Vulkan::HasCallTarget() || Trace::DebugDraw::IsActive())
      return true;
#endif
   if (!objects.restores)
      return false;
   // Which pipelines dynamic rendering will have isn't known when it begins
   if (!render_pass || Game::Registry::HasVulkanCallbacksForEveryDraw())
      return true;
   std::shared_lock lock(objects.event_passes_mutex);
   return objects.event_passes.contains(render_pass->compatibility);
}

VkRenderPass GetPassToBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkRenderPass render_pass)
{
   CommandBuffer* recorded = FindCommandBuffer(dispatch, command_buffer);
   if (!recorded || (!recorded->state.keeps_attachments && !HasEvents(*dispatch.objects, recorded->state.render_pass.get())))
      return render_pass;
   const auto refuse = [&](std::string_view reason) {
      recorded->state.unsplittable = reason;
      return render_pass;
   };
   const std::shared_ptr<const RenderPass> found = recorded->state.render_pass;
   if (!found || recorded->state.attachments.empty())
      return refuse("it has no attachments Luma knows");
   if (found->extended || recorded->state.begin_extended)
      return refuse("it uses extensions");
   if (const std::string_view problem = FindSubpassProblem(*found); !problem.empty())
      return refuse(problem);
   if (const std::string_view problem = FindAttachmentProblem(*found, recorded->state.attachments); !problem.empty())
      return refuse(problem);
   std::scoped_lock lock(found->mutex);
   if (found->splittable == VK_NULL_HANDLE)
      found->splittable = CreatePass(dispatch, *found, false);
   if (found->resumed == VK_NULL_HANDLE)
      found->resumed = CreatePass(dispatch, *found, true);
   if (found->splittable == VK_NULL_HANDLE || found->resumed == VK_NULL_HANDLE)
      return refuse("the driver refused the passes to split it with");
   recorded->state.splittable = true;
   return found->splittable;
}

const VkRenderingInfo* GetRenderingToBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInfo* info)
{
   CommandBuffer* recorded = HasEvents(*dispatch.objects, nullptr) ? FindCommandBuffer(dispatch, command_buffer) : nullptr;
   if (!recorded)
      return info;
   const auto refuse = [&](std::string reason) {
      recorded->state.unsplittable = std::move(reason);
      return info;
   };
   if (info->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT))
      return refuse("it's suspended or resumed");
   const std::span colors(info->pColorAttachments, info->colorAttachmentCount);
   // Of the attachments' extensions, the flags are known to be the same for every part of the pass (DXVK sets them)
   const void* extension = info->pNext;
   const auto check = [&extension](const VkRenderingAttachmentInfo* attachment) {
      const auto* next = attachment ? static_cast<const VkBaseInStructure*>(attachment->pNext) : nullptr;
      if (next && next->sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_FLAGS_INFO_KHR)
         next = next->pNext;
      extension = extension ? extension : next;
   };
   for (const VkRenderingAttachmentInfo& color : colors)
      check(&color);
   check(info->pDepthAttachment);
   check(info->pStencilAttachment);
   if (extension)
      return refuse(std::format("it uses an extension (VkStructureType {})", uint32_t(static_cast<const VkBaseInStructure*>(extension)->sType)));
   auto rendering = std::make_unique<Rendering>();
   rendering->info = *info;
   rendering->flags.reserve(colors.size() + 2);
   const auto copy = [&rendering](const VkRenderingAttachmentInfo& attachment, bool read_only = false) {
      VkRenderingAttachmentInfo copied = attachment;
      copied.storeOp = GetStoreOp(attachment.loadOp, attachment.storeOp, read_only);
      if (attachment.pNext)
      {
         rendering->flags.push_back(*static_cast<const VkRenderingAttachmentFlagsInfoKHR*>(attachment.pNext));
         copied.pNext = &rendering->flags.back();
      }
      return copied;
   };
   for (const VkRenderingAttachmentInfo& color : colors)
      rendering->colors.push_back(copy(color));
   rendering->info.pColorAttachments = rendering->colors.data();
   if (info->pDepthAttachment)
   {
      rendering->depth = copy(*info->pDepthAttachment, (GetReadOnlyAspects(info->pDepthAttachment->imageLayout) & VK_IMAGE_ASPECT_DEPTH_BIT) != 0);
      rendering->info.pDepthAttachment = &rendering->depth;
   }
   if (info->pStencilAttachment)
   {
      rendering->stencil = copy(*info->pStencilAttachment, (GetReadOnlyAspects(info->pStencilAttachment->imageLayout) & VK_IMAGE_ASPECT_STENCIL_BIT) != 0);
      rendering->info.pStencilAttachment = &rendering->stencil;
   }
   recorded->state.rendering = std::move(rendering);
   recorded->state.splittable = true;
   return &recorded->state.rendering->info;
}

void FinishPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   const CommandBuffer* recorded = FindCommandBuffer(dispatch, command_buffer);
   if (!recorded || !recorded->state.splittable || !recorded->state.render_pass)
      return;
   const RenderPass& render_pass = *recorded->state.render_pass;
   const std::vector<VkImageLayout> layouts = GetLastLayouts(render_pass);
   for (size_t i = 0; i < layouts.size() && i < recorded->state.attachments.size(); i++)
   {
      const std::shared_ptr<const ImageView>& view = recorded->state.attachments[i];
      if (layouts[i] == VK_IMAGE_LAYOUT_UNDEFINED || layouts[i] == render_pass.attachments[i].finalLayout || !view || !view->image)
         continue;
      VkImageSubresourceRange range = view->range;
      range.aspectMask = Utils::Format::Vulkan::GetAspects(view->image->format);
      MoveImage(dispatch, command_buffer, view->image->handle, range, layouts[i], render_pass.attachments[i].finalLayout);
   }
}

std::string GetSuspendError(const CommandBuffer& command_buffer)
{
   const CommandBuffer::State& state = command_buffer.state;
   if (!state.in_pass)
      return state.suspending ? "it's between two parts of a suspended dynamic rendering" : "";
   if (state.suspended)
      return {};
   if (state.inherited_pass)
      return "the draw is on a secondary command buffer";
   if (state.queries > 0)
      return "the draw is in an occlusion query, conditional rendering or transform feedback";
   if (state.splittable)
      return {};
   return state.unsplittable.empty() ? "it was begun before Luma needed to" : state.unsplittable;
}

std::string GetPassError(const CommandBuffer& command_buffer, VkPipelineBindPoint bind_point)
{
   if (const std::string error = GetSuspendError(command_buffer); !error.empty())
      return std::format("the game's render pass can't be left: {}", error);
   if (command_buffer.state.conditional)
      return "the game's conditional rendering would apply to it";
   if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS && command_buffer.state.outer_queries > 0)
      return "it would count in the game's query";
   return {};
}

void Leave(const DeviceDispatch& dispatch, CommandBuffer& command_buffer)
{
   CommandBuffer::State& state = command_buffer.state;
   if (!state.in_pass || state.suspended)
      return;
   if (state.rendering)
      dispatch.functions.CmdEndRendering(command_buffer.handle);
   else
   {
      for (size_t subpass = state.subpass + 1; subpass < state.render_pass->subpasses.size(); subpass++)
         dispatch.functions.CmdNextSubpass(command_buffer.handle, VK_SUBPASS_CONTENTS_INLINE);
      dispatch.functions.CmdEndRenderPass(command_buffer.handle);
   }
   state.suspended = true;
}

void Suspend(const DeviceDispatch& dispatch, CommandBuffer& command_buffer)
{
   Leave(dispatch, command_buffer);
   Synchronize(dispatch, command_buffer.handle);
}

void Resume(const DeviceDispatch& dispatch, CommandBuffer& command_buffer)
{
   CommandBuffer::State& state = command_buffer.state;
   if (!state.suspended)
      return;
   state.suspended = false;
   Synchronize(dispatch, command_buffer.handle);
   if (state.rendering)
   {
      Rendering& rendering = *state.rendering;
      for (VkRenderingAttachmentInfo& color : rendering.colors)
         color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      rendering.depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      rendering.stencil.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      dispatch.functions.CmdBeginRendering(command_buffer.handle, &rendering.info);
      for (const Replay* replay : {&rendering.locations, &rendering.input_indices})
      {
         if (*replay)
            (*replay)(dispatch.functions, command_buffer.handle);
      }
      return;
   }
   const VkRenderPassAttachmentBeginInfo imageless = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO,
      .attachmentCount = uint32_t(state.imageless.size()),
      .pAttachments = state.imageless.data()};
   VkRenderPassBeginInfo begin = state.begin;
   begin.pNext = state.imageless.empty() ? nullptr : &imageless;
   begin.renderPass = state.render_pass->resumed;
   dispatch.functions.CmdBeginRenderPass(command_buffer.handle, &begin, state.subpass == 0 ? state.contents : VK_SUBPASS_CONTENTS_INLINE);
   for (uint32_t subpass = 1; subpass <= state.subpass; subpass++)
      dispatch.functions.CmdNextSubpass(command_buffer.handle, subpass == state.subpass ? state.contents : VK_SUBPASS_CONTENTS_INLINE);
}

std::optional<VkImageLayout> FindSuspendedLayout(const CommandBuffer::State& state, VkImage image, const VkImageSubresourceRange& range)
{
   if (!state.splittable || !state.render_pass)
      return std::nullopt;
   for (size_t i = 0; i < state.attachments.size() && i < state.render_pass->attachments.size(); i++)
   {
      const ImageView* view = state.attachments[i].get();
      if (!view || !view->image || view->image->handle != image)
         continue;
      const VkImageSubresourceRange& attached = view->range;
      // A view of a volume can have its slices as layers
      const bool same_layers = view->image->type == VK_IMAGE_TYPE_3D ||
         (attached.baseArrayLayer < range.baseArrayLayer + range.layerCount && range.baseArrayLayer < attached.baseArrayLayer + attached.layerCount);
      if (!same_layers || attached.baseMipLevel >= range.baseMipLevel + range.levelCount || range.baseMipLevel >= attached.baseMipLevel + attached.levelCount)
         continue;
      const VkImageLayout last = GetLastLayouts(*state.render_pass)[i];
      return last != VK_IMAGE_LAYOUT_UNDEFINED ? last : state.render_pass->attachments[i].finalLayout;
   }
   return std::nullopt;
}

VkImageAspectFlags GetMovedAspects(VkFormat format, VkImageLayout layout, VkImageAspectFlagBits aspect)
{
   const bool of_one = layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL || layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL ||
      layout == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL || layout == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL;
   return of_one ? VkImageAspectFlags(aspect) : Utils::Format::Vulkan::GetAspects(format);
}

VkImageMemoryBarrier GetMoveBarrier(VkImage image, const VkImageSubresourceRange& range, VkImageLayout from, VkImageLayout to)
{
   return {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = ANY_ACCESS,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = range,
   };
}

void MoveImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage image, const VkImageSubresourceRange& range, VkImageLayout from,
   VkImageLayout to)
{
   const VkImageMemoryBarrier barrier = GetMoveBarrier(image, range, from, to);
   dispatch.functions.CmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
      &barrier);
}

void Synchronize(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkImageMemoryBarrier> moves)
{
   const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = ANY_ACCESS};
   dispatch.functions.CmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr,
      uint32_t(moves.size()), moves.data());
}
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
