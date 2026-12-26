#include "Handlers/Vulkan/VulkanPassHandlers.hpp"

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace MotionVectors = Effects::MotionVectors::Vulkan;
namespace Readbacks = Resources::CBufferReadback::Vulkan;
namespace Scaling = Resources::Scaling::Vulkan;
namespace Upgrades = Resources::Upgrade::Vulkan;

namespace {
VkRenderPassBeginInfo GetPassToBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderPassBeginInfo& info, VkSubpassContents contents)
{
   VkRenderPassBeginInfo begin = info;
   if (dispatch.objects)
      Scaling::GrowRenderArea(dispatch, begin);
   Upgrades::BeginRenderPass(dispatch, command_buffer, begin);
   RebindPipeline(dispatch, command_buffer);
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::RenderPasses);
#endif
      Vk::OnBeginRenderPass(dispatch, command_buffer, begin, contents);
      MotionVectors::OnBeginPass(dispatch, command_buffer);
      begin.renderPass = Vk::GetPassToBegin(dispatch, command_buffer, begin.renderPass);
   }
   return begin;
}

// After it ended
void OnEndPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (dispatch.objects)
      Vk::FinishPass(dispatch, command_buffer);
   // With the attachments in the layouts the game's pass leaves them in, and ahead of what reads the resolved images
   Upgrades::ResolveAfterPass(dispatch, command_buffer);
   if (dispatch.objects)
   {
#if DEVELOPMENT
      if (Trace::DebugDraw::IsActive())
         Trace::DebugDraw::Vulkan::CapturePassEnd(dispatch, command_buffer);
#endif
      MotionVectors::OnEndPass(dispatch, command_buffer);
      Vk::OnEndPass(dispatch, command_buffer);
      Readbacks::OnEndPass(dispatch, command_buffer);
   }
   Upgrades::EndPass(dispatch, command_buffer);
   Notify(&GameEvents::on_end_pass, command_buffer);
}
} // namespace

void CmdBeginRenderPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.BeginPass(info);
   RunEvent<&DeviceFunctions::CmdBeginRenderPass>(dispatch, command_buffer, info, contents);
   const VkRenderPassBeginInfo begin = GetPassToBegin(dispatch, command_buffer, *info, contents);
   dispatch.functions.CmdBeginRenderPass(command_buffer, &begin, contents);
}

void CmdBeginRenderPass2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderPassBeginInfo* info, const VkSubpassBeginInfo* subpass)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.BeginPass(info);
   RunEvent<&DeviceFunctions::CmdBeginRenderPass2>(dispatch, command_buffer, info, subpass);
   const VkRenderPassBeginInfo begin = GetPassToBegin(dispatch, command_buffer, *info, subpass->contents);
   dispatch.functions.CmdBeginRenderPass2(command_buffer, &begin, subpass);
}

void PreCmdNextSubpass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSubpassContents contents)
{
   if (dispatch.objects)
      Vk::OnNextSubpass(dispatch, command_buffer, contents);
}

void PreCmdNextSubpass2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSubpassBeginInfo* begin, const VkSubpassEndInfo*)
{
   PreCmdNextSubpass(dispatch, command_buffer, begin->contents);
}

void PostCmdEndRenderPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   OnEndPass(dispatch, command_buffer);
}

void PostCmdEndRenderPass2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSubpassEndInfo*)
{
   OnEndPass(dispatch, command_buffer);
}

void CmdBeginRendering(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInfo* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.BeginRendering(info);
   if (dispatch.objects && (info->flags & VK_RENDERING_RESUMING_BIT))
      Vk::OnResumeRendering(dispatch, command_buffer);
   RunEvent<&DeviceFunctions::CmdBeginRendering>(dispatch, command_buffer, info);
   VkRenderingInfo scaled = *info;
   if (dispatch.objects)
      Scaling::GrowRenderArea(dispatch, scaled);
   const Upgrades::RenderingRequest request(dispatch, command_buffer, scaled);
   RebindPipeline(dispatch, command_buffer);
   info = &request.Get();
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::DynamicRenderings);
#endif
      Vk::OnBeginRendering(dispatch, command_buffer, *info);
      MotionVectors::OnBeginPass(dispatch, command_buffer);
      info = Vk::GetRenderingToBegin(dispatch, command_buffer, info);
   }
   dispatch.functions.CmdBeginRendering(command_buffer, info);
}

void PostCmdEndRendering(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   OnEndPass(dispatch, command_buffer);
}

void PostCmdEndRendering2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingEndInfoKHR*)
{
   OnEndPass(dispatch, command_buffer);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
