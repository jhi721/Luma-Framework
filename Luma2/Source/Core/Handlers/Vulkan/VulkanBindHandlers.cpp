#include "Handlers/Vulkan/VulkanBindHandlers.hpp"

#include <algorithm>
#include <span>

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace Upgrades = Resources::Upgrade::Vulkan;

bool UsesOriginal(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point)
{
   const Vk::CommandBuffer* const recorded = dispatch.objects ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   return recorded && recorded->state.uses_original[bind_point];
}

void BindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline, bool original)
{
   const bool graphics = bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
   const std::shared_ptr<const Variants::Built> variant =
      Variants::FindVariant(dispatch, command_buffer, bind_point, pipeline, graphics ? Upgrades::GetTargetFormats(dispatch, command_buffer) : nullptr, original);
   dispatch.functions.CmdBindPipeline(command_buffer, bind_point, variant ? variant->handle : pipeline);
   Variants::ShaderObjects::OnBindPipeline(dispatch, command_buffer, bind_point);
   if (graphics)
      Upgrades::OnBindPipeline(dispatch, command_buffer, pipeline, variant ? variant->formats : nullptr);
   const Variants::Rebound rebound = Variants::OnBindPipeline(dispatch, command_buffer, bind_point, pipeline, variant);
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::PipelineBinds);
#endif
      Vk::OnBindPipeline(dispatch, command_buffer, bind_point, pipeline, variant, rebound.luma ? rebound.luma->set : Resources::LumaCBuffers::Vulkan::Set());
   }
   if (Vk::CommandBuffer* const recorded = original && dispatch.objects ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr)
      recorded->state.uses_original[bind_point] = true;
   if (rebound.lost)
      BindPipeline(dispatch, command_buffer, rebound.lost->bind_point, rebound.lost->game);
}

void OnBindShaders(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, const std::shared_ptr<const Variants::Built>& variant)
{
   const Variants::Rebound rebound = Variants::OnBindPipeline(dispatch, command_buffer, bind_point, VK_NULL_HANDLE, variant);
   if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
      Upgrades::OnBindPipeline(dispatch, command_buffer, VK_NULL_HANDLE, nullptr);
   if (Vk::CommandBuffer* const recorded = dispatch.objects ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr)
      Vk::SetVariant(*recorded, bind_point, variant, rebound.luma ? rebound.luma->set : Resources::LumaCBuffers::Vulkan::Set());
}

void RebindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (const VkPipeline pipeline = Upgrades::GetPipelineToRebind(dispatch, command_buffer); pipeline != VK_NULL_HANDLE)
      BindPipeline(dispatch, command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline, UsesOriginal(dispatch, command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS));
}

void CmdBindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline)
{
   BindPipeline(dispatch, command_buffer, bind_point, pipeline);
}

void CmdBindShadersEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkShaderStageFlagBits* stages, const VkShaderEXT* shaders)
{
   Variants::ShaderObjects::Bind(dispatch, command_buffer, {stages, count}, shaders);
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::ShaderObjectBinds, count);
#endif
      Vk::OnBindShaders(dispatch, command_buffer, {stages, count}, shaders);
   }
   // They take the place of the pipelines, replaced ones included
   for (const VkPipelineBindPoint bind_point : {VK_PIPELINE_BIND_POINT_GRAPHICS, VK_PIPELINE_BIND_POINT_COMPUTE})
   {
      if (std::ranges::any_of(std::span(stages, count), [&](VkShaderStageFlagBits stage) { return (stage == VK_SHADER_STAGE_COMPUTE_BIT) == (bind_point == VK_PIPELINE_BIND_POINT_COMPUTE); }))
         OnBindShaders(dispatch, command_buffer, bind_point, Variants::ShaderObjects::GetVariant(dispatch, command_buffer, bind_point));
   }
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
