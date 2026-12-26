#include "Handlers/Vulkan/VulkanBindHandlers.hpp"

#include <algorithm>
#include <cstddef>
#include <span>

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanLumaCBuffers.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace HeapTail = Resources::HeapTail::Vulkan;
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace Upgrades = Resources::Upgrade::Vulkan;
using Game::CommandEvents::Vulkan::ForEachBindPoint;
using SamplerPatch = Resources::Samplers::Vulkan::Patch;

namespace {
// `data` with Luma's samplers, of a device with `objects`
const void* PushWithTemplate(const DeviceDispatch& dispatch, SamplerPatch& patch, VkCommandBuffer command_buffer, VkDescriptorUpdateTemplate update_template, VkPipelineLayout layout, uint32_t set, const void* data)
{
   const Vk::UpdateTemplate* const found = dispatch.objects->update_templates.Get(update_template);
   if (!found)
      return data;
   if (Game::Registry::GetVulkanEvents().on_push_descriptors)
   {
      Notify(&GameEvents::on_push_descriptors, command_buffer, found->bind_point, layout, set, Vk::GetWrites(*found, data));
      ResumePass(dispatch, command_buffer);
   }
#if DEVELOPMENT
   Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::PushedDescriptors, found->count);
#endif
   const void* const patched = patch.GetTemplateData(*found, data);
   Vk::OnPushDescriptors(dispatch, command_buffer, found->bind_point, layout, set, *found, data, patch.GetSelection());
   return patched;
}
} // namespace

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

// Those that bind the game's descriptors can unbind Luma's set: sets above the bound one only stay when the ones up to it were bound with a
// compatible layout. `live` gives the call its images, `patch` Luma's samplers.

void CmdBindDescriptorSets(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet* sets, uint32_t offset_count, const uint32_t* offsets)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Sets(count, sets);
   RunEvent<&DeviceFunctions::CmdBindDescriptorSets>(dispatch, command_buffer, bind_point, layout, first, count, sets, offset_count, offsets);
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::SetBinds, count);
#endif
      const std::span<const VkDescriptorSet> bound = patch.GetSets(command_buffer, {sets, count});
      Vk::OnBindSets(dispatch, command_buffer, bind_point, layout, first, {sets, count}, bound, {offsets, offset_count});
      sets = bound.data();
   }
   dispatch.functions.CmdBindDescriptorSets(command_buffer, bind_point, layout, first, count, sets, offset_count, offsets);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdPushDescriptorSet(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, uint32_t count, const VkWriteDescriptorSet* writes)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Writes(count, writes);
   RunEvent<&DeviceFunctions::CmdPushDescriptorSet>(dispatch, command_buffer, bind_point, layout, set, count, writes);
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::PushedDescriptors, count);
#endif
      const VkWriteDescriptorSet* const patched = patch.GetWrites({writes, count}).data();
      Vk::OnPushDescriptors(dispatch, command_buffer, bind_point, layout, set, {writes, count}, patch.GetSelection());
      writes = patched;
   }
   dispatch.functions.CmdPushDescriptorSet(command_buffer, bind_point, layout, set, count, writes);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdBindDescriptorSets2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBindDescriptorSetsInfoKHR* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Sets(info);
   RunEvent<&DeviceFunctions::CmdBindDescriptorSets2>(dispatch, command_buffer, info);
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   if (dispatch.objects)
   {
      const VkBindDescriptorSetsInfoKHR* const bound = patch.GetSets(command_buffer, *info);
      ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) {
#if DEVELOPMENT
         Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::SetBinds, info->descriptorSetCount);
#endif
         Vk::OnBindSets(dispatch, command_buffer, bind_point, info->layout, info->firstSet, {info->pDescriptorSets, info->descriptorSetCount}, {bound->pDescriptorSets, bound->descriptorSetCount},
            {info->pDynamicOffsets, info->dynamicOffsetCount});
      });
      info = bound;
   }
   dispatch.functions.CmdBindDescriptorSets2(command_buffer, info);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdPushDescriptorSet2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkPushDescriptorSetInfoKHR* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.Writes(info);
   RunEvent<&DeviceFunctions::CmdPushDescriptorSet2>(dispatch, command_buffer, info);
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   if (dispatch.objects)
   {
      const VkPushDescriptorSetInfoKHR* const patched = patch.GetPush(*info);
      ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) {
#if DEVELOPMENT
         Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::PushedDescriptors, info->descriptorWriteCount);
#endif
         Vk::OnPushDescriptors(dispatch, command_buffer, bind_point, info->layout, info->set, {info->pDescriptorWrites, info->descriptorWriteCount}, patch.GetSelection());
      });
      info = patched;
   }
   dispatch.functions.CmdPushDescriptorSet2(command_buffer, info);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdPushDescriptorSetWithTemplate(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkDescriptorUpdateTemplate update_template, VkPipelineLayout layout, uint32_t set, const void* data)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.TemplateData(update_template, data);
   RunEvent<&DeviceFunctions::CmdPushDescriptorSetWithTemplate>(dispatch, command_buffer, update_template, layout, set, data);
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   if (dispatch.objects)
      data = PushWithTemplate(dispatch, patch, command_buffer, update_template, layout, set, data);
   dispatch.functions.CmdPushDescriptorSetWithTemplate(command_buffer, update_template, layout, set, data);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdPushDescriptorSetWithTemplate2(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkPushDescriptorSetWithTemplateInfoKHR* info)
{
   Live::Call live(&dispatch, dispatch.objects != nullptr, command_buffer);
   live.TemplateData(info);
   RunEvent<&DeviceFunctions::CmdPushDescriptorSetWithTemplate2>(dispatch, command_buffer, info);
   SamplerPatch patch(&dispatch, dispatch.objects != nullptr);
   if (dispatch.objects)
   {
      VkPushDescriptorSetWithTemplateInfoKHR& push = patch.template_push;
      push = *info;
      push.pData = PushWithTemplate(dispatch, patch, command_buffer, info->descriptorUpdateTemplate, info->layout, info->set, info->pData);
      info = &push;
   }
   dispatch.functions.CmdPushDescriptorSetWithTemplate2(command_buffer, info);
   Variants::OnBindSets(dispatch, command_buffer);
}

// The same without images

void CmdBindDescriptorBuffersEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkDescriptorBufferBindingInfoEXT* buffers)
{
   RunEvent<&DeviceFunctions::CmdBindDescriptorBuffersEXT>(dispatch, command_buffer, count, buffers);
   if (dispatch.objects)
      Vk::OnBindDescriptorBuffers(dispatch, command_buffer, {buffers, count});
   dispatch.functions.CmdBindDescriptorBuffersEXT(command_buffer, count, buffers);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdSetDescriptorBufferOffsetsEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const uint32_t* buffers, const VkDeviceSize* offsets)
{
   RunEvent<&DeviceFunctions::CmdSetDescriptorBufferOffsetsEXT>(dispatch, command_buffer, bind_point, layout, first, count, buffers, offsets);
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::DescriptorBufferOffsets, count);
#endif
      Vk::OnSetDescriptorBufferOffsets(dispatch, command_buffer, bind_point, layout, first, {buffers, count}, offsets);
   }
   dispatch.functions.CmdSetDescriptorBufferOffsetsEXT(command_buffer, bind_point, layout, first, count, buffers, offsets);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdSetDescriptorBufferOffsets2EXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSetDescriptorBufferOffsetsInfoEXT* info)
{
   RunEvent<&DeviceFunctions::CmdSetDescriptorBufferOffsets2EXT>(dispatch, command_buffer, info);
   if (dispatch.objects)
   {
      const auto follow = [&](VkPipelineBindPoint bind_point) {
#if DEVELOPMENT
         Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::DescriptorBufferOffsets, info->setCount);
#endif
         Vk::OnSetDescriptorBufferOffsets(dispatch, command_buffer, bind_point, info->layout, info->firstSet, {info->pBufferIndices, info->setCount}, info->pOffsets);
      };
      ForEachBindPoint(info->stageFlags, follow);
      if (Vk::HasRayStages(dispatch, info->stageFlags))
         follow(VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR);
   }
   dispatch.functions.CmdSetDescriptorBufferOffsets2EXT(command_buffer, info);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdBindDescriptorBufferEmbeddedSamplersEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set)
{
   if (dispatch.objects)
      Vk::OnBindEmbeddedSamplers(dispatch, command_buffer, bind_point, layout, set);
   dispatch.functions.CmdBindDescriptorBufferEmbeddedSamplersEXT(command_buffer, bind_point, layout, set);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdBindDescriptorBufferEmbeddedSamplers2EXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBindDescriptorBufferEmbeddedSamplersInfoEXT* info)
{
   if (dispatch.objects)
      ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) { Vk::OnBindEmbeddedSamplers(dispatch, command_buffer, bind_point, info->layout, info->set); });
   dispatch.functions.CmdBindDescriptorBufferEmbeddedSamplers2EXT(command_buffer, info);
   Variants::OnBindSets(dispatch, command_buffer);
}

void CmdPushDataEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkPushDataInfoEXT* info)
{
   RunEvent<&DeviceFunctions::CmdPushDataEXT>(dispatch, command_buffer, info);
   if (dispatch.objects)
   {
#if DEVELOPMENT
      Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::PushConstants);
#endif
      Vk::OnPushData(dispatch, command_buffer, info->offset, {static_cast<const std::byte*>(info->data.address), info->data.size});
   }
   dispatch.functions.CmdPushDataEXT(command_buffer, info);
   Variants::OnPushData(dispatch, command_buffer, info->offset, {static_cast<const std::byte*>(info->data.address), info->data.size});
}

// The game's heap with Luma's end
void CmdBindResourceHeapEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info)
{
   RunEvent<&DeviceFunctions::CmdBindResourceHeapEXT>(dispatch, command_buffer, info);
   const VkBindHeapInfoEXT bound = dispatch.objects ? HeapTail::Extend(dispatch, HeapTail::Heap::Resources, *info) : *info;
   if (dispatch.objects)
      Vk::OnBindHeap(dispatch, command_buffer, false, bound);
   dispatch.functions.CmdBindResourceHeapEXT(command_buffer, &bound);
}

void CmdBindSamplerHeapEXT(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info)
{
   RunEvent<&DeviceFunctions::CmdBindSamplerHeapEXT>(dispatch, command_buffer, info);
   const VkBindHeapInfoEXT bound = dispatch.objects ? HeapTail::Extend(dispatch, HeapTail::Heap::Samplers, *info) : *info;
   if (dispatch.objects)
      Vk::OnBindHeap(dispatch, command_buffer, true, bound);
   dispatch.functions.CmdBindSamplerHeapEXT(command_buffer, &bound);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
