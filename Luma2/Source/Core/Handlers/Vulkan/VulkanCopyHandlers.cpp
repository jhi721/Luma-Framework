#include "Handlers/Vulkan/VulkanCopyHandlers.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#if DEVELOPMENT
#include "Trace/FrameCapture.hpp"
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanTransfers.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace HeapTail = Resources::HeapTail::Vulkan;
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace Readbacks = Resources::CBufferReadback::Vulkan;
namespace Upgrades = Resources::Upgrade::Vulkan;
#if DEVELOPMENT
using Trace::Capture::CopyKind;
using Trace::Vulkan::BufferHandle;
using Trace::Vulkan::ImageHandle;

namespace {
template <typename Source, typename Target, typename Region>
void RecordCopy(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const char* name, CopyKind kind, Source source, Target target, const Region* regions, uint32_t count)
{
   if (!dispatch.objects || !Trace::Capture::IsRecording())
      return;
   Trace::Vulkan::RecordResourceEvent(dispatch, command_buffer, [&](Trace::Capture::Event& event) {
      event.type = Trace::Capture::EventType::Copy;
      event.name = name;
      event.source = Trace::Vulkan::Describe(*dispatch.objects, source);
      event.target = Trace::Vulkan::Describe(*dispatch.objects, target);
      const auto get_mips = [](const Trace::Capture::Resource& resource) { return resource.type == "Buffer" ? 0 : std::max(resource.size[3], 1u); };
      event.copy = Trace::Vulkan::DescribeRegions(kind, std::span(regions, count), get_mips(*event.source), get_mips(*event.target));
      if (kind == CopyKind::Resolve)
         event.copy->resolve_format = event.target->format;
   });
}

template <typename Target>
void RecordClear(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const char* name, Target target, const std::array<float, 4>& values)
{
   if (!dispatch.objects || !Trace::Capture::IsRecording())
      return;
   Trace::Vulkan::RecordResourceEvent(dispatch, command_buffer, [&](Trace::Capture::Event& event) {
      event.type = Trace::Capture::EventType::Clear;
      event.name = name;
      event.target = Trace::Vulkan::Describe(*dispatch.objects, target);
      event.clear_values = values;
   });
}

void RecordAttachmentClears(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkClearAttachment> clears)
{
   const Vk::CommandBuffer* recorded = Trace::Capture::IsRecording() ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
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
      RecordClear(dispatch, command_buffer, "vkCmdClearAttachments", ImageHandle{view->image->handle},
         is_color ? std::array{color[0], color[1], color[2], color[3]}
                  : std::array{clear.clearValue.depthStencil.depth, float(clear.clearValue.depthStencil.stencil), 0.f, 0.f});
   }
}
} // namespace
#endif

void CmdCopyImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageCopy* regions)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(source, source_layout, target, target_layout, count, regions);
   if (RunEvent<&DeviceFunctions::CmdCopyImage>(dispatch, command_buffer, source, source_layout, target, target_layout, count, regions))
      return;
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdCopyImage", CopyKind::Region, ImageHandle{source}, ImageHandle{target}, regions, count);
#endif
   if (!Upgrades::CopyImage(dispatch, command_buffer, source, source_layout, target, target_layout, {regions, count}))
      dispatch.functions.CmdCopyImage(command_buffer, source, source_layout, target, target_layout, count, regions);
}

void CmdCopyImage2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyImageInfo2* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(info);
   if (RunEvent<&DeviceFunctions::CmdCopyImage2>(dispatch, command_buffer, info))
      return;
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdCopyImage2", CopyKind::Region, ImageHandle{info->srcImage}, ImageHandle{info->dstImage}, info->pRegions, info->regionCount);
#endif
   if (!Upgrades::CopyImage(dispatch, command_buffer, *info))
      dispatch.functions.CmdCopyImage2(command_buffer, info);
}

void CmdBlitImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageBlit* regions, VkFilter filter)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(source, source_layout, target, target_layout, count, regions);
   if (RunEvent<&DeviceFunctions::CmdBlitImage>(dispatch, command_buffer, source, source_layout, target, target_layout, count, regions, filter))
      return;
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdBlitImage", CopyKind::Region, ImageHandle{source}, ImageHandle{target}, regions, count);
#endif
   if (!Upgrades::BlitImage(dispatch, command_buffer, source, source_layout, target, target_layout, {regions, count}, filter))
      dispatch.functions.CmdBlitImage(command_buffer, source, source_layout, target, target_layout, count, regions, filter);
}

void CmdBlitImage2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBlitImageInfo2* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(info);
   if (RunEvent<&DeviceFunctions::CmdBlitImage2>(dispatch, command_buffer, info))
      return;
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdBlitImage2", CopyKind::Region, ImageHandle{info->srcImage}, ImageHandle{info->dstImage}, info->pRegions, info->regionCount);
#endif
   if (!Upgrades::BlitImage(dispatch, command_buffer, *info))
      dispatch.functions.CmdBlitImage2(command_buffer, info);
}

void CmdResolveImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageResolve* regions)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(source, source_layout, target, target_layout, count, regions);
   if (RunEvent<&DeviceFunctions::CmdResolveImage>(dispatch, command_buffer, source, source_layout, target, target_layout, count, regions))
      return;
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdResolveImage", CopyKind::Resolve, ImageHandle{source}, ImageHandle{target}, regions, count);
#endif
   if (!Upgrades::ResolveImage(dispatch, command_buffer, source, source_layout, target, target_layout, {regions, count}))
      dispatch.functions.CmdResolveImage(command_buffer, source, source_layout, target, target_layout, count, regions);
}

void CmdResolveImage2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkResolveImageInfo2* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(info);
   if (RunEvent<&DeviceFunctions::CmdResolveImage2>(dispatch, command_buffer, info))
      return;
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdResolveImage2", CopyKind::Resolve, ImageHandle{info->srcImage}, ImageHandle{info->dstImage}, info->pRegions, info->regionCount);
#endif
   if (!Upgrades::ResolveImage(dispatch, command_buffer, *info))
      dispatch.functions.CmdResolveImage2(command_buffer, info);
}

void CmdCopyBufferToImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer source, VkImage target, VkImageLayout layout, uint32_t count, const VkBufferImageCopy* regions)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(target, layout, count, regions);
   if (RunEvent<&DeviceFunctions::CmdCopyBufferToImage>(dispatch, command_buffer, source, target, layout, count, regions))
      return;
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdCopyBufferToImage", CopyKind::Region, BufferHandle{source}, ImageHandle{target}, regions, count);
#endif
   if (!Upgrades::CopyBufferToImage(dispatch, command_buffer, source, target, layout, {regions, count}))
      dispatch.functions.CmdCopyBufferToImage(command_buffer, source, target, layout, count, regions);
}

void CmdCopyBufferToImage2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyBufferToImageInfo2* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(info);
   if (RunEvent<&DeviceFunctions::CmdCopyBufferToImage2>(dispatch, command_buffer, info))
      return;
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdCopyBufferToImage2", CopyKind::Region, BufferHandle{info->srcBuffer}, ImageHandle{info->dstImage}, info->pRegions, info->regionCount);
#endif
   if (!Upgrades::CopyBufferToImage(dispatch, command_buffer, *info))
      dispatch.functions.CmdCopyBufferToImage2(command_buffer, info);
}

void CmdCopyImageToBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage source, VkImageLayout layout, VkBuffer target, uint32_t count, const VkBufferImageCopy* regions)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(source, layout, count, regions);
   if (RunEvent<&DeviceFunctions::CmdCopyImageToBuffer>(dispatch, command_buffer, source, layout, target, count, regions))
      return;
   if (dispatch.objects)
      Vk::OnWriteWholeBuffer(dispatch, command_buffer, target);
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdCopyImageToBuffer", CopyKind::Region, ImageHandle{source}, BufferHandle{target}, regions, count);
#endif
   if (!Upgrades::CopyImageToBuffer(dispatch, command_buffer, source, layout, target, {regions, count}))
      dispatch.functions.CmdCopyImageToBuffer(command_buffer, source, layout, target, count, regions);
}

void CmdCopyImageToBuffer2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyImageToBufferInfo2* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Copy(info);
   if (RunEvent<&DeviceFunctions::CmdCopyImageToBuffer2>(dispatch, command_buffer, info))
      return;
   if (dispatch.objects)
      Vk::OnWriteWholeBuffer(dispatch, command_buffer, info->dstBuffer);
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdCopyImageToBuffer2", CopyKind::Region, ImageHandle{info->srcImage}, BufferHandle{info->dstBuffer}, info->pRegions, info->regionCount);
#endif
   if (!Upgrades::CopyImageToBuffer(dispatch, command_buffer, *info))
      dispatch.functions.CmdCopyImageToBuffer2(command_buffer, info);
}

void CmdPipelineBarrier(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags, uint32_t memory_count, const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Barriers(image_count, images);
   RunEvent<&DeviceFunctions::CmdPipelineBarrier>(dispatch, command_buffer, from, to, flags, memory_count, memory, buffer_count, buffers, image_count, images);
   if (dispatch.objects)
   {
      Vk::OnBarriers(dispatch, command_buffer, std::span(images, image_count));
      Readbacks::OnBarriers(dispatch, command_buffer, std::span(buffers, buffer_count));
   }
   dispatch.functions.CmdPipelineBarrier(command_buffer, from, to, flags, memory_count, memory, buffer_count, buffers, image_count, images);
}

void CmdPipelineBarrier2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDependencyInfo* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Dependencies(1, info);
   RunEvent<&DeviceFunctions::CmdPipelineBarrier2>(dispatch, command_buffer, info);
   if (dispatch.objects)
   {
      Vk::OnBarriers(dispatch, command_buffer, *info);
      Readbacks::OnBarriers(dispatch, command_buffer, *info);
   }
   dispatch.functions.CmdPipelineBarrier2(command_buffer, info);
}

// What it says happens at the wait
void CmdSetEvent2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkEvent event, const VkDependencyInfo* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Dependencies(1, info, false);
   dispatch.functions.CmdSetEvent2(command_buffer, event, info);
}

void CmdWaitEvents(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkEvent* events, VkPipelineStageFlags from, VkPipelineStageFlags to, uint32_t memory_count, const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Barriers(image_count, images);
   RunEvent<&DeviceFunctions::CmdWaitEvents>(dispatch, command_buffer, count, events, from, to, memory_count, memory, buffer_count, buffers, image_count, images);
   if (dispatch.objects)
   {
      Vk::OnBarriers(dispatch, command_buffer, std::span(images, image_count));
      Readbacks::OnBarriers(dispatch, command_buffer, std::span(buffers, buffer_count));
   }
   dispatch.functions.CmdWaitEvents(command_buffer, count, events, from, to, memory_count, memory, buffer_count, buffers, image_count, images);
}

void CmdWaitEvents2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkEvent* events, const VkDependencyInfo* infos)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Dependencies(count, infos);
   RunEvent<&DeviceFunctions::CmdWaitEvents2>(dispatch, command_buffer, count, events, infos);
   if (dispatch.objects)
   {
      for (uint32_t i = 0; i < count; i++)
      {
         Vk::OnBarriers(dispatch, command_buffer, infos[i]);
         Readbacks::OnBarriers(dispatch, command_buffer, infos[i]);
      }
   }
   dispatch.functions.CmdWaitEvents2(command_buffer, count, events, infos);
}

bool PreCmdCopyBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer source, VkBuffer target, uint32_t count, const VkBufferCopy* regions)
{
   if (RunEvent<&DeviceFunctions::CmdCopyBuffer>(dispatch, command_buffer, source, target, count, regions))
      return true;
   if (dispatch.objects)
      Vk::OnCopyToBuffer(dispatch, command_buffer, source, target, std::span(regions, count));
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdCopyBuffer", CopyKind::BufferRegion, BufferHandle{source}, BufferHandle{target}, regions, count);
#endif
   return false;
}

bool PreCmdCopyBuffer2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkCopyBufferInfo2* info)
{
   if (RunEvent<&DeviceFunctions::CmdCopyBuffer2>(dispatch, command_buffer, info))
      return true;
   if (dispatch.objects)
      Vk::OnCopyToBuffer(dispatch, command_buffer, info->srcBuffer, info->dstBuffer, std::span(info->pRegions, info->regionCount));
#if DEVELOPMENT
   RecordCopy(dispatch, command_buffer, "vkCmdCopyBuffer2", CopyKind::BufferRegion, BufferHandle{info->srcBuffer}, BufferHandle{info->dstBuffer}, info->pRegions, info->regionCount);
#endif
   return false;
}

bool PreCmdUpdateBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize size, const void* data)
{
   if (RunEvent<&DeviceFunctions::CmdUpdateBuffer>(dispatch, command_buffer, target, offset, size, data))
      return true;
   if (dispatch.objects)
   {
      Vk::OnWriteBuffer(dispatch, command_buffer, target, offset, size);
#if DEVELOPMENT
      Trace::Vulkan::RecordBufferUpdate(dispatch, command_buffer, target, offset, size);
#endif
   }
   return false;
}

void PreCmdFillBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer target, VkDeviceSize offset, VkDeviceSize& size, uint32_t)
{
   if (!dispatch.objects)
      return;
   size = HeapTail::GetSizeToFill(dispatch, target, offset, size);
   Vk::OnWriteBuffer(dispatch, command_buffer, target, offset, size);
#if DEVELOPMENT
   RecordClear(dispatch, command_buffer, "vkCmdFillBuffer", BufferHandle{target}, {});
#endif
}

void CmdClearColorImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearColorValue* color, uint32_t count, const VkImageSubresourceRange* ranges)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Clear(image, layout, count, ranges);
   if (RunEvent<&DeviceFunctions::CmdClearColorImage>(dispatch, command_buffer, image, layout, color, count, ranges))
      return;
#if DEVELOPMENT
   RecordClear(dispatch, command_buffer, "vkCmdClearColorImage", ImageHandle{image}, {color->float32[0], color->float32[1], color->float32[2], color->float32[3]});
#endif
   dispatch.functions.CmdClearColorImage(command_buffer, image, layout, color, count, ranges);
}

void CmdClearDepthStencilImage(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value, uint32_t count, const VkImageSubresourceRange* ranges)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Clear(image, layout, count, ranges);
   if (RunEvent<&DeviceFunctions::CmdClearDepthStencilImage>(dispatch, command_buffer, image, layout, value, count, ranges))
      return;
#if DEVELOPMENT
   RecordClear(dispatch, command_buffer, "vkCmdClearDepthStencilImage", ImageHandle{image}, {value->depth, float(value->stencil), 0.f, 0.f});
#endif
   dispatch.functions.CmdClearDepthStencilImage(command_buffer, image, layout, value, count, ranges);
}

void CmdClearAttachments(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkClearAttachment* attachments, uint32_t rect_count, const VkClearRect* rects)
{
   if (RunEvent<&DeviceFunctions::CmdClearAttachments>(dispatch, command_buffer, count, attachments, rect_count, rects))
      return;
#if DEVELOPMENT
   if (dispatch.objects)
   {
      if (Vk::CommandBuffer* const recorded = Vk::FindCommandBuffer(dispatch, command_buffer))
         Trace::Vulkan::GetRecording(*recorded).writes++;
      RecordAttachmentClears(dispatch, command_buffer, {attachments, count});
   }
#endif
   const std::optional<std::vector<VkClearRect>> scaled = Upgrades::RescaleClears(dispatch, command_buffer, {rects, rect_count});
   if (!scaled)
      dispatch.functions.CmdClearAttachments(command_buffer, count, attachments, rect_count, rects);
   else if (!scaled->empty())
      dispatch.functions.CmdClearAttachments(command_buffer, count, attachments, uint32_t(scaled->size()), scaled->data());
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
