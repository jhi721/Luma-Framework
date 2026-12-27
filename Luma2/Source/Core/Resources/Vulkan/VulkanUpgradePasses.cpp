#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgradesState.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Utils/Recycle.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
namespace {
using Utils::Vulkan::Arena;
using Utils::Vulkan::FindInChain;

template <typename Info>
constexpr bool IS_V2 = std::is_same_v<Info, VkRenderPassCreateInfo2>;

const VkSubpassDescriptionDepthStencilResolve* FindDepthResolve(const VkSubpassDescription2& subpass)
{
   return FindInChain<VkSubpassDescriptionDepthStencilResolve>(subpass.pNext, VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE);
}

// ---- Copies of the create infos ----

struct Copier
{
   Arena& arena;
   DeviceState& state;

   template <typename Info, typename Fix>
   VkBaseOutStructure* CopyInfo(const VkBaseInStructure* info, Fix&& fix)
   {
      Info* copy = arena.Copy(reinterpret_cast<const Info*>(info), 1);
      fix(*copy);
      return reinterpret_cast<VkBaseOutStructure*>(copy);
   }

   VkAttachmentReference2* CopyReferences(const VkAttachmentReference2* references, uint32_t count)
   {
      VkAttachmentReference2* copies = arena.Copy(references, count);
      for (uint32_t i = 0; copies && i < count; i++)
         copies[i].pNext = CopyChain(copies[i].pNext);
      return copies;
   }

   VkAttachmentReference* CopyReferences(const VkAttachmentReference* references, uint32_t count) { return arena.Copy(references, count); }

   VkBaseOutStructure* CopyChained(const VkBaseInStructure* info)
   {
      constexpr auto KEEP = [](auto&) {};
      switch (info->sType)
      {
      case VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO:
         return CopyInfo<VkRenderPassMultiviewCreateInfo>(info, [&](auto& copy) {
            copy.pViewMasks = arena.Copy(copy.pViewMasks, copy.subpassCount);
            copy.pViewOffsets = arena.Copy(copy.pViewOffsets, copy.dependencyCount);
            copy.pCorrelationMasks = arena.Copy(copy.pCorrelationMasks, copy.correlationMaskCount);
         });
      case VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO:
         return CopyInfo<VkRenderPassInputAttachmentAspectCreateInfo>(info, [&](auto& copy) { copy.pAspectReferences = arena.Copy(copy.pAspectReferences, copy.aspectReferenceCount); });
      case VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT: return CopyInfo<VkRenderPassFragmentDensityMapCreateInfoEXT>(info, KEEP);
      case VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE:
         return CopyInfo<VkSubpassDescriptionDepthStencilResolve>(info, [&](auto& copy) { copy.pDepthStencilResolveAttachment = CopyReferences(copy.pDepthStencilResolveAttachment, 1); });
      case VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR:
         return CopyInfo<VkFragmentShadingRateAttachmentInfoKHR>(info, [&](auto& copy) { copy.pFragmentShadingRateAttachment = CopyReferences(copy.pFragmentShadingRateAttachment, 1); });
      case VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT: return CopyInfo<VkAttachmentDescriptionStencilLayout>(info, KEEP);
      case VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_STENCIL_LAYOUT: return CopyInfo<VkAttachmentReferenceStencilLayout>(info, KEEP);
      case VK_STRUCTURE_TYPE_MEMORY_BARRIER_2: return CopyInfo<VkMemoryBarrier2>(info, KEEP);
      default:
         LogOnce(state, std::format("a structure of a render pass is left out of the passes drawing to upgraded images (VkStructureType {})", uint32_t(info->sType)));
         return nullptr;
      }
   }

   const void* CopyChain(const void* chain)
   {
      VkBaseOutStructure head = {};
      VkBaseOutStructure* last = &head;
      for (const auto* info = static_cast<const VkBaseInStructure*>(chain); info; info = info->pNext)
      {
         if (VkBaseOutStructure* copy = CopyChained(info))
         {
            copy->pNext = nullptr;
            last->pNext = copy;
            last = copy;
         }
      }
      return head.pNext;
   }

   template <typename Info>
   Info CopyPass(const Info& info)
   {
      Info copy = info;
      copy.pNext = CopyChain(info.pNext);
      copy.pAttachments = arena.Copy(info.pAttachments, info.attachmentCount);
      copy.pDependencies = arena.Copy(info.pDependencies, info.dependencyCount);
      auto* subpasses = arena.Copy(info.pSubpasses, info.subpassCount);
      copy.pSubpasses = subpasses;
      for (auto& subpass : std::span(subpasses, info.subpassCount))
      {
         subpass.pInputAttachments = CopyReferences(subpass.pInputAttachments, subpass.inputAttachmentCount);
         subpass.pResolveAttachments = CopyReferences(subpass.pResolveAttachments, subpass.colorAttachmentCount);
         subpass.pColorAttachments = CopyReferences(subpass.pColorAttachments, subpass.colorAttachmentCount);
         subpass.pDepthStencilAttachment = CopyReferences(subpass.pDepthStencilAttachment, 1);
         subpass.pPreserveAttachments = arena.Copy(subpass.pPreserveAttachments, subpass.preserveAttachmentCount);
         if constexpr (IS_V2<Info>)
            subpass.pNext = CopyChain(subpass.pNext);
      }
      if constexpr (IS_V2<Info>)
      {
         copy.pCorrelatedViewMasks = arena.Copy(info.pCorrelatedViewMasks, info.correlatedViewMaskCount);
         for (auto& attachment : std::span(const_cast<VkAttachmentDescription2*>(copy.pAttachments), info.attachmentCount))
            attachment.pNext = CopyChain(attachment.pNext);
         for (auto& dependency : std::span(const_cast<VkSubpassDependency2*>(copy.pDependencies), info.dependencyCount))
            dependency.pNext = CopyChain(dependency.pNext);
      }
      return copy;
   }
};

// ---- What tells passes apart ----

void Write(std::string& key, std::initializer_list<uint64_t> values)
{
   for (const uint64_t value : values)
      std::format_to(std::back_inserter(key), "{:x},", value);
}

template <typename Info>
uint32_t GetViewMask(const Info& info, uint32_t subpass)
{
   if constexpr (IS_V2<Info>)
      return info.pSubpasses[subpass].viewMask;
   else
   {
      const auto* multiview = FindInChain<VkRenderPassMultiviewCreateInfo>(info.pNext, VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO);
      return multiview && subpass < multiview->subpassCount ? multiview->pViewMasks[subpass] : 0;
   }
}

// The same for the passes Vulkan calls compatible, but for the dependencies: a game may not know they count. `order` gets the attachments it's
// made from (RenderPass::references).
template <typename Info>
std::string DescribeShape(const Info& info, std::vector<uint32_t>* order = nullptr)
{
   std::string key;
   const auto write = [&]<typename Reference>(const Reference* references, uint32_t count) {
      while (references && count > 0 && references[count - 1].attachment == VK_ATTACHMENT_UNUSED)
         count--;
      for (uint32_t i = 0; references && i < count; i++)
      {
         const uint32_t attachment = references[i].attachment;
         if (order)
            order->push_back(attachment);
         if (attachment < info.attachmentCount)
            Write(key, {uint64_t(info.pAttachments[attachment].format), uint64_t(info.pAttachments[attachment].samples)});
         else
            key += "-,";
      }
      key += '|';
   };
   for (uint32_t i = 0; i < info.subpassCount; i++)
   {
      const auto& subpass = info.pSubpasses[i];
      write(subpass.pColorAttachments, subpass.colorAttachmentCount);
      write(subpass.pInputAttachments, subpass.inputAttachmentCount);
      write(subpass.pDepthStencilAttachment, 1);
      // Ignored with one subpass
      if (info.subpassCount > 1)
         write(subpass.pResolveAttachments, subpass.colorAttachmentCount);
      Write(key, {GetViewMask(info, i)});
      key += ';';
   }
   return key;
}

template <typename Info>
std::vector<uint32_t> ListReferences(const Info& info)
{
   std::vector<uint32_t> order;
   DescribeShape(info, &order);
   if constexpr (IS_V2<Info>)
   {
      for (const auto& subpass : std::span(info.pSubpasses, info.subpassCount))
      {
         const auto* resolve = FindDepthResolve(subpass);
         order.push_back(resolve && resolve->pDepthStencilResolveAttachment ? resolve->pDepthStencilResolveAttachment->attachment : VK_ATTACHMENT_UNUSED);
      }
   }
   else
      order.resize(order.size() + info.subpassCount, VK_ATTACHMENT_UNUSED);
   if (const auto& subpass = info.pSubpasses[0]; info.subpassCount == 1 && subpass.pResolveAttachments)
   {
      for (const auto& reference : std::span(subpass.pResolveAttachments, subpass.colorAttachmentCount))
         order.push_back(reference.attachment);
   }
   return order;
}

// Formats per attachment of a pass, by its references
std::vector<VkFormat> ToReferences(const RenderPass& pass, const std::vector<VkFormat>& formats)
{
   std::vector<VkFormat> ordered;
   for (const uint32_t attachment : formats.empty() ? std::vector<uint32_t>() : pass.references)
      ordered.push_back(attachment < formats.size() ? formats[attachment] : VK_FORMAT_UNDEFINED);
   return ordered;
}

// The other way around, for a pass of the same `game_pass`
std::vector<VkFormat> FromReferences(const RenderPass& pass, const std::vector<VkFormat>& ordered)
{
   std::vector<VkFormat> formats;
   if (!ordered.empty())
      formats.resize(pass.extended ? pass.info2.attachmentCount : pass.info.attachmentCount);
   for (size_t i = 0; i < ordered.size() && i < pass.references.size(); i++)
   {
      if (pass.references[i] < formats.size() && ordered[i] != VK_FORMAT_UNDEFINED)
         formats[pass.references[i]] = ordered[i];
   }
   return formats;
}

// Of the pass with its real formats: what a pipeline's pass must match
template <typename Info>
std::string DescribePass(const Info& info)
{
   std::string key = DescribeShape(info);
   for (const auto& dependency : std::span(info.pDependencies, info.dependencyCount))
   {
      Write(key, {dependency.srcSubpass, dependency.dstSubpass, dependency.srcStageMask, dependency.dstStageMask, dependency.srcAccessMask, dependency.dstAccessMask, dependency.dependencyFlags});
   }
   return key;
}

// ---- Twins ----

template <typename Info>
VkRenderPass Create(const DeviceState& state, const Info& info)
{
   Hooks::Scope::Guard scope;
   VkRenderPass created = VK_NULL_HANDLE;
   VkResult result = VK_ERROR_EXTENSION_NOT_PRESENT;
   if constexpr (IS_V2<Info>)
      result = state.functions.CreateRenderPass2(state.device, &info, nullptr, &created);
   else
      result = state.functions.CreateRenderPass(state.device, &info, nullptr, &created);
   return result == VK_SUCCESS ? created : VK_NULL_HANDLE;
}

// It can be done once the pass ended: nothing in it needs the result, or changes what it's made from
template <typename Info>
bool CanResolveAfter(const Info& info, uint32_t subpass, uint32_t source, uint32_t target)
{
   uint32_t target_uses = 0;
   bool source_used_later = false;
   for (uint32_t i = 0; i < info.subpassCount; i++)
   {
      const auto& used = info.pSubpasses[i];
      const auto look_at = [&](const auto* references, uint32_t count) {
         for (uint32_t j = 0; references && j < count; j++)
         {
            target_uses += references[j].attachment == target ? 1 : 0;
            source_used_later |= references[j].attachment == source && i > subpass;
         }
      };
      look_at(used.pInputAttachments, used.inputAttachmentCount);
      look_at(used.pColorAttachments, used.colorAttachmentCount);
      look_at(used.pResolveAttachments, used.colorAttachmentCount);
      look_at(used.pDepthStencilAttachment, 1);
      if constexpr (IS_V2<Info>)
      {
         if (const auto* resolve = FindDepthResolve(used))
            look_at(resolve->pDepthStencilResolveAttachment, 1);
      }
   }
   return target_uses == 1 && !source_used_later;
}

void LogLostResolve(DeviceState& state, std::string_view reason)
{
   LogOnce(state, std::format("a pass resolves an upgraded image to another format or the other way around, its result is lost: {}", reason));
}

// Null when the driver refuses it. With the pass's mutex held.
template <typename Info>
std::unique_ptr<const RenderPass::Twin> MakeTwin(const DeviceDispatch& dispatch, const RenderPass& pass, const Info& info, const std::vector<VkFormat>& formats)
{
   DeviceState& state = *dispatch.upgrades;
   // Luma's own copy, put back as it was below
   const std::span attachments(const_cast<std::remove_const_t<std::remove_pointer_t<decltype(info.pAttachments)>>*>(info.pAttachments), info.attachmentCount);
   const std::vector game(attachments.begin(), attachments.end());
   const auto is_upgraded = [&](uint32_t attachment) { return attachment < formats.size() && formats[attachment] != VK_FORMAT_UNDEFINED; };
   for (uint32_t i = 0; i < attachments.size(); i++)
   {
      if (is_upgraded(i))
         attachments[i].format = formats[i];
   }
   std::vector<RenderPass::Resolve> resolves;
   std::vector<std::pair<uint32_t*, uint32_t>> dropped;
   const auto drop = [&](const uint32_t& attachment) {
      auto* reference = const_cast<uint32_t*>(&attachment);
      dropped.emplace_back(reference, std::exchange(*reference, VK_ATTACHMENT_UNUSED));
   };
   for (uint32_t index = 0; index < info.subpassCount; index++)
   {
      const auto& subpass = info.pSubpasses[index];
      if constexpr (IS_V2<Info>)
      {
         const auto* resolve = FindDepthResolve(subpass);
         if (resolve && resolve->pDepthStencilResolveAttachment && subpass.pDepthStencilAttachment && resolve->pDepthStencilResolveAttachment->attachment != VK_ATTACHMENT_UNUSED &&
            is_upgraded(resolve->pDepthStencilResolveAttachment->attachment) != is_upgraded(subpass.pDepthStencilAttachment->attachment))
         {
            LogLostResolve(state, "only a pass can resolve depth");
            drop(resolve->pDepthStencilResolveAttachment->attachment);
         }
      }
      for (uint32_t i = 0; subpass.pResolveAttachments && i < subpass.colorAttachmentCount; i++)
      {
         const uint32_t color = subpass.pColorAttachments[i].attachment;
         const uint32_t resolve = subpass.pResolveAttachments[i].attachment;
         if (color >= attachments.size() || resolve >= attachments.size() || attachments[color].format == attachments[resolve].format)
            continue;
         if (CanResolveAfter(info, index, color, resolve))
         {
            resolves.push_back({.source = color, .target = resolve, .source_layout = attachments[color].finalLayout, .target_layout = attachments[resolve].finalLayout, .keeps_target = attachments[resolve].initialLayout != VK_IMAGE_LAYOUT_UNDEFINED, .view_mask = GetViewMask(info, index)});
            attachments[color].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
         }
         else
            LogLostResolve(state, "the pass goes on using one of the two");
         drop(subpass.pResolveAttachments[i].attachment);
      }
   }
   auto twin = std::make_unique<RenderPass::Twin>(formats, Create(state, info), nullptr, std::move(resolves));
   if (twin->handle != VK_NULL_HANDLE)
   {
      std::scoped_lock lock(state.formats_mutex);
      const std::string key = std::format("{}>{}", static_cast<const void*>(pass.game_pass), DescribePass(info));
      auto target = state.formats.find(key);
      const VkRenderPass pipelines_pass = target == state.formats.end() ? Create(state, info) : VK_NULL_HANDLE;
      if (pipelines_pass != VK_NULL_HANDLE)
      {
         target = state.formats.emplace(key, std::make_unique<TargetFormats>(pass.game_pass, pipelines_pass)).first;
         GetCounters().passes++;
      }
      twin->target = target != state.formats.end() ? target->second.get() : nullptr;
   }
   if (twin->target && dispatch.objects)
   {
      std::vector<VkFormat> game_formats;
      for (const auto& attachment : game)
         game_formats.push_back(attachment.format);
      Tracking::Vulkan::AddRenderPass(*dispatch.objects, twin->handle, info, game_formats);
   }
   for (const auto& [reference, attachment] : dropped)
      *reference = attachment;
   std::ranges::copy(game, attachments.begin());
   if (twin->target)
      return twin;
   LogOnce(state, "the driver refused a render pass for upgraded images: the game is told there's no memory left");
   Hooks::Scope::Guard scope;
   state.functions.DestroyRenderPass(state.device, twin->handle, nullptr);
   return nullptr;
}

// Null when the driver refuses it, asked again the next time: the game's own pass doesn't fit its framebuffers' images
const RenderPass::Twin* GetTwin(const DeviceDispatch& dispatch, RenderPass& pass, const std::vector<VkFormat>& formats)
{
   std::scoped_lock lock(pass.mutex);
   const auto it = std::ranges::find(pass.twins, formats, [](const auto& twin) -> const std::vector<VkFormat>& { return twin->formats; });
   if (it != pass.twins.end())
      return it->get();
   std::unique_ptr<const RenderPass::Twin> twin = pass.extended ? MakeTwin(dispatch, pass, pass.info2, formats) : MakeTwin(dispatch, pass, pass.info, formats);
   return twin ? pass.twins.emplace_back(std::move(twin)).get() : nullptr;
}

void DestroyTwins(DeviceState& state, RenderPass& pass)
{
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(pass.mutex);
   for (const auto& twin : pass.twins)
      state.functions.DestroyRenderPass(state.device, twin->handle, nullptr);
   pass.twins.clear();
}

void DestroyTwins(DeviceState& state, Framebuffer& framebuffer)
{
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(framebuffer.mutex);
   for (const Framebuffer::Twin& twin : framebuffer.twins)
      state.functions.DestroyFramebuffer(state.device, twin.handle, nullptr);
   framebuffer.twins.clear();
}

template <typename Info>
void AddPass(const DeviceDispatch& dispatch, VkRenderPass handle, const Info& info)
{
   if (!dispatch.upgrades)
      return;
   DeviceState& state = *dispatch.upgrades;
   // The same handle again: the one there may have twins already
   if (std::shared_ptr<RenderPass> existing = state.passes.Find(handle))
   {
      state.passes.Add(handle, std::move(existing));
      return;
   }
   auto pass = std::make_shared<RenderPass>();
   Copier copier = {pass->arena, state};
   pass->extended = IS_V2<Info>;
   if constexpr (IS_V2<Info>)
      pass->info2 = copier.CopyPass(info);
   else
      pass->info = copier.CopyPass(info);
   pass->references = ListReferences(info);
   {
      std::scoped_lock lock(state.formats_mutex);
      pass->game_pass = &*state.game_passes.insert(DescribeShape(info)).first;
   }
   state.passes.Add(handle, std::move(pass));
}

Views FindViews(const DeviceState& state, std::span<const VkImageView> handles)
{
   Views views;
   for (const VkImageView handle : handles)
      views.push_back(FindView(state, handle));
   return views;
}

// Per view the format of an upgraded image, UNDEFINED for the others. Empty when none is.
std::vector<VkFormat> GetFormats(const Views& views)
{
   std::vector<VkFormat> formats;
   for (const auto& view : views)
      formats.push_back(view && view->image->upgraded && view->image->HasOtherFormat() ? view->image->format.real : VK_FORMAT_UNDEFINED);
   if (std::ranges::all_of(formats, [](VkFormat format) { return format == VK_FORMAT_UNDEFINED; }))
      formats.clear();
   return formats;
}

bool IsResized(const std::shared_ptr<const ImageView>& view)
{
   return view && view->image->IsResized();
}

// Of the game's coordinates in a pass that draws to all of `views`, null for the images Luma has nothing to know about, and whether they aren't resized
// alike. `fixed`: it has another one that isn't resized.
std::pair<Math::float2, bool> GetScale(const Views& views, bool fixed = false)
{
   if (std::ranges::none_of(views, IsResized))
      return {UNSCALED, false};
   std::optional<Math::float2> scale = fixed ? std::optional(UNSCALED) : std::nullopt;
   bool clashes = false;
   for (const auto& view : views)
   {
      const Math::float2 found = view ? view->image->GetScale(view->range.baseMipLevel) : UNSCALED;
      if (!scale)
         scale = found;
      // The sizes of small mips are rounded
      clashes |= std::abs(scale->x - found.x) > 0.02f * found.x || std::abs(scale->y - found.y) > 0.02f * found.y;
      scale = {std::min(scale->x, found.x), std::min(scale->y, found.y)};
   }
   // None can be smaller than the pass: that size fits all, and it's the game's own unless some shrank
   return {*scale, clashes};
}

// A pass begins with images that aren't resized alike, after AgreeOnScale. Those resized differently, or not yet, are from before and after a change of
// the scale: the game is about to make the older one again.
void SettleClash(const DeviceDispatch& dispatch, DeviceState& state, const Views& views, std::span<const VkImageView> handles, bool fixed = false)
{
   const auto is_current = [&](const std::shared_ptr<const ImageView>& view) { return IsResized(view) || (view && IsToBeScaled(dispatch, state, *view->image)); };
   if ((fixed || !std::ranges::all_of(views, is_current)) && Live::AreCurrent(dispatch, handles))
      KeepClashing(dispatch, state, views);
}

// The game's size of a pass or a framebuffer in its images
Math::uint2 Rescale(Math::uint2 size, Math::float2 scale, const Views& views)
{
   if (scale == UNSCALED)
      return size;
   size = {std::max(uint32_t(std::lround(double(size.x) * scale.x)), 1u), std::max(uint32_t(std::lround(double(size.y) * scale.y)), 1u)};
   for (const auto& view : views)
   {
      const Math::uint2 largest = view ? view->image->GetSize(view->range.baseMipLevel) : size;
      size = {std::min(size.x, largest.x), std::min(size.y, largest.y)};
   }
   return size;
}

VkRect2D Clamp(const VkRect2D& rect, const VkRect2D& to)
{
   const auto clamp = [](int32_t start, uint32_t length, int32_t to_start, uint32_t to_length) {
      const int32_t end = to_start + int32_t(to_length);
      const int32_t first = std::clamp(start, to_start, end);
      return std::pair(first, uint32_t(std::clamp(start + int32_t(length), first, end) - first));
   };
   const auto [x, width] = clamp(rect.offset.x, rect.extent.width, to.offset.x, to.extent.width);
   const auto [y, height] = clamp(rect.offset.y, rect.extent.height, to.offset.y, to.extent.height);
   return {{x, y}, {width, height}};
}

void ScaleArea(Recording& recording, VkRect2D& area, Math::uint2 size)
{
   area = Clamp(Scaling::Vulkan::Rescale(area, recording.scale), {{0, 0}, {size.x, size.y}});
   recording.area = area;
}

// Why vkCmdResolveImage can't do it, empty when it can
std::string_view CheckResolve(const ImageView* source, const ImageView* target)
{
   if (!source || !target)
      return "Luma doesn't know one of the images";
   // Of a plain image, it's what its bytes are
   if (source->image->format.game != target->image->format.game || source->game_format != source->image->format.game || target->game_format != target->image->format.game)
      return "a view has another format than its image";
   if (!(source->image->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !(target->image->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
      return "one of the images can't be copied";
   if (source->image->type != VK_IMAGE_TYPE_2D || target->image->type != VK_IMAGE_TYPE_2D)
      return "it's between the layers of one and the slices of the other";
   return {};
}

void AddResolve(DeviceState& state, Recording& recording, PendingResolve&& resolve)
{
   if (const std::string_view reason = CheckResolve(resolve.source.get(), resolve.target.get()); !reason.empty())
      return LogLostResolve(state, reason);
   recording.resolves.push_back(std::move(resolve));
}

// An imageless framebuffer says how its images were made, which isn't as the game asked any more. Null when the driver refuses it.
VkFramebuffer GetTwin(DeviceState& state, Framebuffer& framebuffer, VkRenderPass pass, Framebuffer::Twin&& twin)
{
   std::scoped_lock lock(framebuffer.mutex);
   for (const Framebuffer::Twin& made : framebuffer.twins)
   {
      if (made.formats == twin.formats && made.usages == twin.usages && made.sizes == twin.sizes && made.size == twin.size)
         return made.handle;
   }
   const std::vector<VkFormat>& formats = twin.formats;
   std::vector<VkFramebufferAttachmentImageInfo> images = framebuffer.images;
   for (size_t i = 0; i < images.size() && i < twin.usages.size(); i++)
   {
      if (twin.usages[i] != 0)
         images[i].usage = twin.usages[i];
      if (twin.sizes[i].x != 0)
         images[i].width = twin.sizes[i].x, images[i].height = twin.sizes[i].y;
      if (i >= formats.size() || formats[i] == VK_FORMAT_UNDEFINED)
         continue;
      images[i].flags &= ~VkImageCreateFlags(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT);
      images[i].viewFormatCount = 1;
      images[i].pViewFormats = &formats[i];
   }
   const VkFramebufferAttachmentsCreateInfo attachments = {
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO, .attachmentImageInfoCount = uint32_t(images.size()), .pAttachmentImageInfos = images.data()};
   VkFramebufferCreateInfo info = framebuffer.info;
   info.pNext = &attachments;
   info.renderPass = pass;
   info.width = twin.size.x;
   info.height = twin.size.y;
   Hooks::Scope::Guard scope;
   if (state.functions.CreateFramebuffer(state.device, &info, nullptr, &twin.handle) != VK_SUCCESS)
   {
      LogOnce(state, "the driver refused a framebuffer for upgraded images: the game is told there's no memory left");
      return VK_NULL_HANDLE;
   }
   return framebuffer.twins.emplace_back(std::move(twin)).handle;
}

// Dynamic rendering. With `formats_mutex` held.
const TargetFormats* Intern(DeviceState& state, TargetFormats&& formats)
{
   std::string key = "d";
   for (const FormatPair& color : formats.colors)
      Write(key, {uint64_t(color.game), uint64_t(color.real)});
   Write(key, {uint64_t(formats.depth.game), uint64_t(formats.depth.real), uint64_t(formats.stencil.game), uint64_t(formats.stencil.real)});
   std::unique_ptr<TargetFormats>& target = state.formats[key];
   if (!target)
   {
      target = std::make_unique<TargetFormats>(std::move(formats));
      GetCounters().passes++;
   }
   return target.get();
}

void Refuse(DeviceState& state, Recording& recording)
{
   recording.refused = true;
   state.has_refused = true;
}

std::string DescribeInherited(const VkCommandBufferInheritanceRenderingInfo& info)
{
   std::string key;
   for (uint32_t i = 0; i < info.colorAttachmentCount; i++)
      Write(key, {uint64_t(info.pColorAttachmentFormats[i])});
   key += '|';
   Write(key, {uint64_t(info.depthAttachmentFormat), uint64_t(info.stencilAttachmentFormat)});
   return key;
}

size_t GetSize(VkStructureType type)
{
   switch (uint32_t(type)) // One is of an extension newer than the headers
   {
   case VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO: return sizeof(VkCommandBufferInheritanceRenderingInfo);
   case VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_CONDITIONAL_RENDERING_INFO_EXT: return sizeof(VkCommandBufferInheritanceConditionalRenderingInfoEXT);
   case VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR: return sizeof(VkRenderingAttachmentLocationInfoKHR);
   case VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR: return sizeof(VkRenderingInputAttachmentIndexInfoKHR);
   case VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD: return sizeof(VkAttachmentSampleCountInfoAMD);
   case VK_STRUCTURE_TYPE_MULTIVIEW_PER_VIEW_ATTRIBUTES_INFO_NVX: return sizeof(VkMultiviewPerViewAttributesInfoNVX);
   case VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_DESCRIPTOR_HEAP_INFO_EXT: return sizeof(VkCommandBufferInheritanceDescriptorHeapInfoEXT);
   case VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_VIEWPORT_SCISSOR_INFO_NV: return sizeof(VkCommandBufferInheritanceViewportScissorInfoNV);
   default: return 0;
   }
}
} // namespace

void DestroyPasses(DeviceState& state)
{
   state.framebuffers.RemoveIf([&](Framebuffer& framebuffer) {
      DestroyTwins(state, framebuffer);
      return true;
   });
   state.passes.RemoveIf([&](RenderPass& pass) {
      DestroyTwins(state, pass);
      return true;
   });
   Hooks::Scope::Guard scope;
   std::scoped_lock lock(state.formats_mutex);
   for (const auto& [key, formats] : state.formats)
      state.functions.DestroyRenderPass(state.device, formats->pass, nullptr);
   GetCounters().passes -= uint32_t(state.formats.size());
   state.last_formats.clear();
   state.last_rendering.clear();
   state.formats.clear();
}

void AddRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const VkRenderPassCreateInfo& info)
{
   AddPass(dispatch, render_pass, info);
}

void AddRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass, const VkRenderPassCreateInfo2& info)
{
   AddPass(dispatch, render_pass, info);
}

void RemoveRenderPass(const DeviceDispatch& dispatch, VkRenderPass render_pass)
{
   const std::shared_ptr<RenderPass> removed = dispatch.upgrades ? dispatch.upgrades->passes.Remove(render_pass) : nullptr;
   if (!removed)
      return;
   for (const auto& twin : removed->twins)
   {
      if (dispatch.objects && twin->handle != VK_NULL_HANDLE)
         Tracking::Vulkan::RemoveRenderPass(dispatch, twin->handle);
   }
   DestroyTwins(*dispatch.upgrades, *removed);
}

const std::string* FindGamePass(const DeviceState& state, VkRenderPass render_pass)
{
   const std::shared_ptr<const RenderPass> pass = state.passes.Find(render_pass);
   return pass ? pass->game_pass : nullptr;
}

bool PrepareFramebuffer(const DeviceDispatch& dispatch, VkFramebufferCreateInfo& info)
{
   DeviceState* state = GetActive(dispatch);
   if (!state || (info.flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT))
      return true;
   const Views views = FindViews(*state, {info.pAttachments, info.attachmentCount});
   const std::vector<VkFormat> formats = GetFormats(views);
   const Math::float2 scale = GetScale(views).first;
   const std::shared_ptr<RenderPass> pass = formats.empty() && scale == UNSCALED ? nullptr : state->passes.Find(info.renderPass);
   if (!pass)
      return true;
   {
      std::scoped_lock lock(state->formats_mutex);
      state->last_formats[pass->game_pass] = {ToReferences(*pass, formats), scale};
   }
   const RenderPass::Twin* twin = formats.empty() ? nullptr : GetTwin(dispatch, *pass, formats);
   if (!twin && !formats.empty())
      return false;
   if (twin)
      info.renderPass = twin->handle;
   const Math::uint2 size = Rescale({info.width, info.height}, scale, views);
   info.width = size.x;
   info.height = size.y;
   return true;
}

void AddFramebuffer(const DeviceDispatch& dispatch, VkFramebuffer framebuffer, const VkFramebufferCreateInfo& game)
{
   if (!dispatch.upgrades)
      return;
   DeviceState& state = *dispatch.upgrades;
   auto added = std::make_shared<Framebuffer>();
   added->imageless = (game.flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) != 0;
   if (added->imageless)
   {
      added->info = game;
      added->info.pNext = nullptr;
      added->info.pAttachments = nullptr;
      if (const auto* attachments = FindInChain<VkFramebufferAttachmentsCreateInfo>(game.pNext, VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO))
         added->images.assign(attachments->pAttachmentImageInfos, attachments->pAttachmentImageInfos + attachments->attachmentImageInfoCount);
      for (VkFramebufferAttachmentImageInfo& image : added->images)
         image.pViewFormats = added->arena.Copy(image.pViewFormats, image.viewFormatCount);
   }
   else if (state.active)
   {
      added->views = FindViews(state, {game.pAttachments, game.attachmentCount});
      added->formats = GetFormats(added->views);
      added->layers = game.layers;
      std::tie(added->scale, added->clashes) = GetScale(added->views);
      if (added->clashes)
         added->handles.assign(game.pAttachments, game.pAttachments + game.attachmentCount);
      added->size = Rescale({game.width, game.height}, added->scale, added->views);
   }
   if (added->imageless || !added->formats.empty() || added->scale != UNSCALED || added->clashes || state.has_seeds || state.scales)
      state.framebuffers.Add(framebuffer, std::move(added));
}

void RemoveFramebuffer(const DeviceDispatch& dispatch, VkFramebuffer framebuffer)
{
   if (const std::shared_ptr<Framebuffer> removed = dispatch.upgrades ? dispatch.upgrades->framebuffers.Remove(framebuffer) : nullptr)
      DestroyTwins(*dispatch.upgrades, *removed);
}

std::vector<const TargetFormats*> GetKnownFormats(const DeviceState& state)
{
   std::vector<const TargetFormats*> known;
   if (!state.active)
      return known;
   std::scoped_lock lock(const_cast<DeviceState&>(state).formats_mutex);
   for (const auto& [key, formats] : state.formats)
      known.push_back(formats.get());
   return known;
}

bool CopyInherited(const void* first, std::vector<InheritedStructure>& chain, VkStructureType last)
{
   const void* next = nullptr;
   for (auto* structure = static_cast<const VkBaseInStructure*>(first); structure; structure = structure->pNext)
   {
      const size_t size = GetSize(structure->sType);
      if (size == 0)
         return false;
      std::memcpy(&chain.emplace_back(), structure, size);
      if (structure->sType == last)
      {
         next = structure->pNext;
         break;
      }
   }
   for (InheritedStructure& structure : chain | std::views::reverse)
   {
      structure.base.pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(next));
      next = &structure;
   }
   return true;
}

BeginRequest::BeginRequest(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo& game) : info(game)
{
   DeviceState* state = GetTracking(dispatch);
   Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr;
   if (!recording)
      return;
   ReleaseTemporaries(*state, *recording);
   static_cast<Recorded&>(*recording) = {.inherits = game.pInheritanceInfo && (game.flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT),
      .resolves = Utils::Recycle(recording->resolves),
      .attachments = Utils::Recycle(recording->attachments),
      .targets = Utils::Recycle(recording->targets),
      .candidates = Utils::Recycle(recording->candidates),
      .calls_in_memory = Utils::Recycle(recording->calls_in_memory)};
   if (!recording->inherits)
      return;
   inheritance = *game.pInheritanceInfo;
   if (inheritance.renderPass != VK_NULL_HANDLE)
   {
      const std::shared_ptr<RenderPass> pass = state->passes.Find(inheritance.renderPass);
      const std::shared_ptr<const Framebuffer> framebuffer = inheritance.framebuffer != VK_NULL_HANDLE ? state->framebuffers.Find(inheritance.framebuffer) : nullptr;
      if (!pass)
         return;
      recording->pass = pass->game_pass;
      std::vector<VkFormat> formats;
      if (framebuffer && !framebuffer->imageless)
      {
         formats = framebuffer->formats;
         recording->scale = framebuffer->scale;
         EnterPass(*state, *recording, pass, framebuffer->views);
      }
      else if (inheritance.framebuffer == VK_NULL_HANDLE || framebuffer)
      {
         std::scoped_lock lock(state->formats_mutex);
         if (recording->ran.pass == pass->game_pass)
         {
            formats = FromReferences(*pass, recording->ran.attachments);
            recording->scale = recording->ran.scale;
         }
         else if (const auto it = state->last_formats.find(pass->game_pass); it != state->last_formats.end())
         {
            formats = FromReferences(*pass, it->second.first);
            recording->scale = it->second.second;
         }
         // The one it runs with isn't known yet, and can be Luma's even if no image of it is upgraded
         inheritance.framebuffer = VK_NULL_HANDLE;
         info.pInheritanceInfo = &inheritance;
      }
      if (formats.empty())
      {
         // It may have lost its framebuffer
         info.pInheritanceInfo = &inheritance;
         return;
      }
      const RenderPass::Twin* twin = GetTwin(dispatch, *pass, formats);
      if (!twin)
      {
         refused = true;
         Refuse(*state, *recording);
         return;
      }
      recording->formats = twin->target;
      inheritance.renderPass = twin->handle;
      info.pInheritanceInfo = &inheritance;
      return;
   }
   const auto* found = FindInChain<VkCommandBufferInheritanceRenderingInfo>(inheritance.pNext, VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO);
   if (!found)
      return;
   const VkCommandBufferInheritanceRenderingInfo& rendering = *found;
   recording->inherited = DescribeInherited(rendering);
   {
      std::scoped_lock lock(state->formats_mutex);
      if (recording->ran.inherited == recording->inherited)
         std::tie(recording->formats, recording->scale) = std::tie(recording->ran.formats, recording->ran.scale);
      else if (const auto it = state->last_rendering.find(recording->inherited); it != state->last_rendering.end())
         std::tie(recording->formats, recording->scale) = it->second;
      else
      {
         // Only the formats are there: those Luma upgrades images of are taken for upgraded ones, until a pass shows otherwise
         const auto get = [&](VkFormat format) {
            const auto view = state->view_formats.find(format);
            return view != state->view_formats.end() ? FormatPair{format, view->second.first} : FormatPair();
         };
         TargetFormats formats = {.depth = get(rendering.depthAttachmentFormat), .stencil = get(rendering.stencilAttachmentFormat)};
         for (uint32_t i = 0; i < rendering.colorAttachmentCount; i++)
            formats.colors.push_back(get(rendering.pColorAttachmentFormats[i]));
         const bool upgraded = formats.depth != FormatPair() || formats.stencil != FormatPair() || std::ranges::any_of(formats.colors, [](const FormatPair& color) { return color != FormatPair(); });
         recording->formats = upgraded ? Intern(*state, std::move(formats)) : nullptr;
      }
   }
   if (!recording->formats)
      return;
   if (!CopyInherited(inheritance.pNext, chain))
   {
      LogOnce(*state, "a secondary command buffer inherits a structure Luma doesn't know, it can't draw to upgraded images");
      recording->formats = nullptr;
      return;
   }
   inheritance.pNext = &chain.front();
   for (InheritedStructure& structure : chain)
   {
      if (structure.base.sType != VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO)
         continue;
      const TargetFormats& formats = *recording->formats;
      const auto replace = [](VkFormat& format, const FormatPair& pair) {
         if (pair.real != VK_FORMAT_UNDEFINED && format == pair.game)
            format = pair.real;
      };
      colors.assign(rendering.pColorAttachmentFormats, rendering.pColorAttachmentFormats + rendering.colorAttachmentCount);
      for (size_t i = 0; i < colors.size() && i < formats.colors.size(); i++)
         replace(colors[i], formats.colors[i]);
      structure.rendering.pColorAttachmentFormats = colors.data();
      replace(structure.rendering.depthAttachmentFormat, formats.depth);
      replace(structure.rendering.stencilAttachmentFormat, formats.stencil);
   }
   info.pInheritanceInfo = &inheritance;
}

void BeginRenderPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkRenderPassBeginInfo& info)
{
   DeviceState* state = GetTracking(dispatch);
   Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr;
   if (!recording)
      return;
   recording->formats = nullptr;
   recording->pass = nullptr;
   recording->attachments.clear();
   recording->scale = UNSCALED;
   recording->area.reset();
   const std::shared_ptr<RenderPass> pass = state->passes.Find(info.renderPass);
   if (!pass)
      return;
   recording->pass = pass->game_pass;
   const std::shared_ptr<Framebuffer> framebuffer = state->framebuffers.Find(info.framebuffer);
   std::vector<VkFormat> formats;
   Views views;
   std::span<const VkImageView> handles;
   bool clashes = false;
   if (framebuffer && !framebuffer->imageless)
   {
      formats = framebuffer->formats;
      views = framebuffer->views;
      handles = framebuffer->handles;
      recording->scale = framebuffer->scale;
      clashes = framebuffer->clashes;
   }
   else if (const auto* attachments = framebuffer ? FindInChain<VkRenderPassAttachmentBeginInfo>(info.pNext, VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) : nullptr)
   {
      handles = {attachments->pAttachments, attachments->attachmentCount};
      views = FindViews(*state, handles);
      formats = GetFormats(views);
      std::tie(recording->scale, clashes) = GetScale(views);
   }
   {
      std::scoped_lock lock(state->formats_mutex);
      if (!formats.empty() || recording->scale != UNSCALED)
         state->last_formats[pass->game_pass] = {ToReferences(*pass, formats), recording->scale};
      else if (!state->last_formats.empty())
         state->last_formats.erase(pass->game_pass);
   }
   AgreeOnScale(dispatch, *state, views, false);
   if (clashes)
      SettleClash(dispatch, *state, views, handles);
   EnterPass(*state, *recording, pass, views);
   Framebuffer::Twin needed = {.formats = formats};
   if (framebuffer && framebuffer->imageless)
   {
      needed.size = Rescale({framebuffer->info.width, framebuffer->info.height}, recording->scale, views);
      for (size_t i = 0; i < views.size() && i < framebuffer->images.size(); i++)
      {
         needed.usages.push_back(views[i] && views[i]->image->usage != framebuffer->images[i].usage ? views[i]->image->usage : 0);
         needed.sizes.push_back(views[i] && views[i]->image->IsResized() ? views[i]->image->GetSize(views[i]->range.baseMipLevel) : Math::uint2());
      }
   }
   const VkRect2D game_area = info.renderArea;
   if (recording->scale != UNSCALED)
      ScaleArea(*recording, info.renderArea, framebuffer->imageless ? needed.size : framebuffer->size);
   // An imageless one that says how its images are now, for `info`'s pass
   const auto replace_framebuffer = [&] {
      if (const VkFramebuffer imageless = GetTwin(*state, *framebuffer, info.renderPass, std::move(needed)); imageless != VK_NULL_HANDLE)
         info.framebuffer = imageless;
      else
         Refuse(*state, *recording);
   };
   if (formats.empty())
   {
      if (std::ranges::any_of(needed.usages, [](VkImageUsageFlags usage) { return usage != 0; }) || std::ranges::any_of(needed.sizes, [](Math::uint2 size) { return size.x != 0; }))
         replace_framebuffer();
      return;
   }
   const RenderPass::Twin* const twin = GetTwin(dispatch, *pass, formats);
   if (!twin)
      return Refuse(*state, *recording);
   info.renderPass = twin->handle;
   if (framebuffer->imageless)
      replace_framebuffer();
   recording->formats = twin->target;
   recording->attachments = ToReferences(*pass, formats);
   for (const RenderPass::Resolve& resolve : twin->resolves)
   {
      AddResolve(*state, *recording,
         {
            .source = resolve.source < views.size() ? views[resolve.source] : nullptr,
            .target = resolve.target < views.size() ? views[resolve.target] : nullptr,
            .source_layout = resolve.source_layout,
            .target_layout = resolve.target_layout,
            .keeps_target = resolve.keeps_target,
            .area = game_area,
            .layers = framebuffer->imageless ? framebuffer->info.layers : framebuffer->layers,
            .view_mask = resolve.view_mask,
         });
   }
}

void RenderingRequest::ScaleTargets(const DeviceDispatch& dispatch, DeviceState& state, Recording& recording)
{
   if (!state.has_resized && !state.scales)
      return;
   std::vector<VkImageView> handles;
   const auto add_attachment = [&](const VkRenderingAttachmentInfo* attachment) {
      if (!attachment || attachment->imageView == VK_NULL_HANDLE)
         return;
      handles.push_back(attachment->imageView);
      if (attachment->resolveMode != VK_RESOLVE_MODE_NONE && attachment->resolveImageView != VK_NULL_HANDLE)
         handles.push_back(attachment->resolveImageView);
   };
   for (uint32_t i = 0; i < info.colorAttachmentCount; i++)
      add_attachment(&info.pColorAttachments[i]);
   add_attachment(info.pDepthAttachment);
   add_attachment(info.pStencilAttachment);
   const Views views = FindViews(state, handles);
   // Their images are as large as the game's area needs
   bool fixed = false;
   for (auto* chained = static_cast<const VkBaseInStructure*>(info.pNext); chained; chained = chained->pNext)
   {
      if (chained->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR)
         fixed |= reinterpret_cast<const VkRenderingFragmentShadingRateAttachmentInfoKHR*>(chained)->imageView != VK_NULL_HANDLE;
      else if (chained->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_INFO_EXT)
         fixed |= reinterpret_cast<const VkRenderingFragmentDensityMapAttachmentInfoEXT*>(chained)->imageView != VK_NULL_HANDLE;
   }
   AgreeOnScale(dispatch, state, views, fixed);
   bool clashes = false;
   std::tie(recording.scale, clashes) = GetScale(views, fixed);
   if (clashes)
      SettleClash(dispatch, state, views, handles, fixed);
   if (recording.scale == UNSCALED)
      return;
   // As far as the images go
   constexpr Math::uint2 LARGEST = {32768, 32768};
   ScaleArea(recording, info.renderArea, Rescale(LARGEST, {std::max(recording.scale.x, 1.f), std::max(recording.scale.y, 1.f)}, views));
}

RenderingRequest::RenderingRequest(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInfo& game) : info(game)
{
   DeviceState* state = GetActive(dispatch);
   Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr;
   if (!recording)
      return;
   recording->formats = nullptr;
   recording->pass = nullptr;
   recording->attachments.clear();
   recording->scale = UNSCALED;
   recording->area.reset();
   ScaleTargets(dispatch, *state, *recording);
   bool upgraded = false;
   const auto get = [&](VkImageView view) {
      const std::shared_ptr<const ImageView> found = view != VK_NULL_HANDLE ? state->views.Find(view) : nullptr;
      const bool converted = found && found->image->HasOtherFormat();
      upgraded |= converted;
      return converted ? FormatPair{found->game_format, found->image->format.real} : FormatPair();
   };
   const auto drop = [](VkRenderingAttachmentInfo& attachment) {
      attachment.resolveMode = VK_RESOLVE_MODE_NONE;
      attachment.resolveImageView = VK_NULL_HANDLE;
   };
   TargetFormats formats;
   for (const VkRenderingAttachmentInfo& color : std::span(game.pColorAttachments, game.colorAttachmentCount))
   {
      const FormatPair format = formats.colors.emplace_back(get(color.imageView));
      if (color.resolveMode == VK_RESOLVE_MODE_NONE || color.imageView == VK_NULL_HANDLE || get(color.resolveImageView).real == format.real)
         continue;
      if (colors.empty())
         colors.assign(game.pColorAttachments, game.pColorAttachments + game.colorAttachmentCount);
      VkRenderingAttachmentInfo& changed = colors[formats.colors.size() - 1];
      drop(changed);
      changed.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      info.pColorAttachments = colors.data();
      // The part that ends it does it for a suspended one
      if (!(game.flags & VK_RENDERING_SUSPENDING_BIT))
         AddResolve(*state, *recording,
            {
               .source = FindView(*state, color.imageView),
               .target = FindView(*state, color.resolveImageView),
               .source_layout = color.imageLayout,
               .target_layout = color.resolveImageLayout,
               .area = game.renderArea,
               .layers = game.layerCount,
               .view_mask = game.viewMask,
            });
   }
   const auto get_depth = [&](const VkRenderingAttachmentInfo*& attachment, VkRenderingAttachmentInfo& changed) {
      if (!attachment)
         return FormatPair();
      const FormatPair format = get(attachment->imageView);
      if (attachment->resolveMode != VK_RESOLVE_MODE_NONE && attachment->imageView != VK_NULL_HANDLE && get(attachment->resolveImageView).real != format.real)
      {
         LogLostResolve(*state, "only a pass can resolve depth");
         changed = *attachment;
         drop(changed);
         attachment = &changed;
      }
      return format;
   };
   formats.depth = get_depth(info.pDepthAttachment, depth);
   formats.stencil = get_depth(info.pStencilAttachment, stencil);
   if (state->has_seeds)
   {
      Views targets;
      for (const VkRenderingAttachmentInfo& color : std::span(game.pColorAttachments, game.colorAttachmentCount))
         targets.push_back(FindView(*state, color.imageView));
      EnterPass(*state, *recording, nullptr, std::move(targets));
   }
   if (!upgraded)
      return;
   std::scoped_lock lock(state->formats_mutex);
   recording->formats = Intern(*state, std::move(formats));
}

void EndPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   DeviceState* state = GetActive(dispatch);
   if (Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr)
   {
      recording->formats = nullptr;
      recording->scale = UNSCALED;
      recording->area.reset();
      LeavePass(*recording);
   }
}

Math::float2 GetPassScale(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   DeviceState* state = GetActive(dispatch);
   const Recording* recording = state && state->has_resized ? FindRecording(*state, command_buffer) : nullptr;
   return recording ? recording->scale : UNSCALED;
}

std::optional<std::vector<VkClearRect>> RescaleClears(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkClearRect> rects)
{
   const Math::float2 scale = GetPassScale(dispatch, command_buffer);
   if (scale == UNSCALED)
      return std::nullopt;
   const Recording& recording = *FindRecording(*dispatch.upgrades, command_buffer);
   std::vector<VkClearRect> scaled;
   for (VkClearRect clear : rects)
   {
      clear.rect = Scaling::Vulkan::Rescale(clear.rect, scale);
      if (recording.area)
         clear.rect = Clamp(clear.rect, *recording.area);
      // Between two pixels of a smaller image
      if (clear.rect.extent.width > 0 && clear.rect.extent.height > 0)
         scaled.push_back(clear);
   }
   Scaling::CountClearRectRescale();
   return scaled;
}

bool IsRefused(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   const Recording* recording = HasRefused(dispatch) ? FindRecording(*dispatch.upgrades, command_buffer) : nullptr;
   return recording && recording->refused;
}

void Refuse(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   DeviceState* state = GetActive(dispatch);
   if (Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr)
      Refuse(*state, *recording);
}

bool HasRefused(const DeviceDispatch& dispatch)
{
   return dispatch.upgrades && dispatch.upgrades->has_refused.load(std::memory_order_relaxed);
}

std::span<const VkCommandBuffer> ExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries,
   std::vector<VkCommandBuffer>& kept)
{
   DeviceState* state = GetActive(dispatch);
   Recording* recording = state ? FindRecording(*state, command_buffer) : nullptr;
   if (!recording)
      return secondaries;
   const TargetFormats* const formats = recording->formats;
   // What they bound is what's bound after them, or nothing
   recording->pipeline = VK_NULL_HANDLE;
   recording->pipeline_formats = nullptr;
   std::shared_lock lock(state->recordings_mutex);
   for (const VkCommandBuffer secondary : secondaries)
   {
      const auto it = state->recordings.find(secondary);
      if (it == state->recordings.end())
         continue;
      // It's the primary one that's submitted
      recording->calls_in_memory.append_range(it->second->calls_in_memory);
      if (!it->second->inherits)
         continue;
      std::scoped_lock formats_lock(state->formats_mutex);
      it->second->ran = {.pass = recording->pass, .attachments = recording->attachments, .inherited = it->second->inherited, .formats = formats, .scale = recording->scale};
   }
   const auto fits = [&](VkCommandBuffer secondary) {
      const auto it = state->recordings.find(secondary);
      return it == state->recordings.end() || !it->second->inherits || (it->second->formats == formats && it->second->scale == recording->scale && !it->second->refused);
   };
   if (std::ranges::all_of(secondaries, fits))
      return secondaries;
   for (const VkCommandBuffer secondary : secondaries)
   {
      if (fits(secondary))
      {
         kept.push_back(secondary);
         continue;
      }
      GetCounters().skipped_secondaries++;
      Recording& skipped = *state->recordings.at(secondary);
      std::scoped_lock formats_lock(state->formats_mutex);
      const bool again = std::exchange(skipped.skipped, true);
      if (again)
         GetCounters().stale_secondaries++;
      if (skipped.refused)
         continue;
      if (again)
         LogOnce(*state, "the game goes on running a secondary command buffer without recording it again, it was recorded for other formats or sizes than the pass's: its draws are missing");
      else
         LogOnce(*state, "a secondary command buffer was recorded without its images for other formats or sizes than the pass's, its draws are skipped until the game records it again");
      if (!skipped.inherited.empty())
         state->last_rendering[skipped.inherited] = {formats, recording->scale};
   }
   return kept;
}
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
