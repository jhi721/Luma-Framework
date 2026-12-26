#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <vector>

#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#if DEVELOPMENT
#include "Trace/FrameCapture.hpp"
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanTransfers.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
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
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
