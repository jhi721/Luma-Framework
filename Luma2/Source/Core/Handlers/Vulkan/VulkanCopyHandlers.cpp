#include "Handlers/Vulkan/VulkanCopyHandlers.hpp"

#include <algorithm>
#include <span>

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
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
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace Upgrades = Resources::Upgrade::Vulkan;
#if DEVELOPMENT
using Trace::Capture::CopyKind;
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
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
