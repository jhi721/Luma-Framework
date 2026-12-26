#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Handlers/Vulkan/VulkanPassHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanUnmovedDetours.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
namespace MotionVectors = Effects::MotionVectors::Vulkan;

VkRenderPassBeginInfo GetPassToBegin(const Context& context, VkCommandBuffer command_buffer, const VkRenderPassBeginInfo& info, VkSubpassContents contents)
{
   VkRenderPassBeginInfo begin = info;
   if (!context.from_game)
      return begin;
   if (context.followed)
      Scaling::GrowRenderArea(*context.dispatch, begin);
   Upgrades::BeginRenderPass(*context.dispatch, command_buffer, begin);
   Handlers::Vulkan::RebindPipeline(*context.dispatch, command_buffer);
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
} // namespace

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
   Handlers::Vulkan::RebindPipeline(*context.dispatch, command_buffer);
   info = &request.Get();
   LUMA_FOLLOW(LUMA_COUNT(DynamicRenderings, 1) Vk::OnBeginRendering(*context.dispatch, command_buffer, *info);
      MotionVectors::OnBeginPass(*context.dispatch, command_buffer);
      info = Vk::GetRenderingToBegin(*context.dispatch, command_buffer, info))
   context->functions.CmdBeginRendering(command_buffer, info);
}

void VKAPI_CALL DetourCmdNextSubpass(VkCommandBuffer command_buffer, VkSubpassContents contents)
{
   HandleBefore<&DeviceFunctions::CmdNextSubpass, &Handlers::Vulkan::PreCmdNextSubpass>(command_buffer, contents);
}

void VKAPI_CALL DetourCmdNextSubpass2(VkCommandBuffer command_buffer, const VkSubpassBeginInfo* begin, const VkSubpassEndInfo* end)
{
   HandleBefore<&DeviceFunctions::CmdNextSubpass2, &Handlers::Vulkan::PreCmdNextSubpass2>(command_buffer, begin, end);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
