#include <optional>
#include <span>

#include "Game/Vulkan/VulkanCommandEvents.hpp"
#include "Handlers/Vulkan/VulkanBindHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanUnmovedDetours.hpp"
#include "Resources/Vulkan/VulkanHeapTail.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
using Game::CommandEvents::Vulkan::ForEachBindPoint;

// `data` with Luma's samplers
const void* PushWithTemplate(const Context& context, SamplerPatch& patch, VkCommandBuffer command_buffer, VkDescriptorUpdateTemplate update_template,
   VkPipelineLayout layout, uint32_t set, const void* data)
{
   const Vk::UpdateTemplate* const found = context->objects->update_templates.Get(update_template);
   if (!found)
      return data;
   if (Game::Registry::GetVulkanEvents().on_push_descriptors)
   {
      Notify(&GameEvents::on_push_descriptors, command_buffer, found->bind_point, layout, set, Vk::GetWrites(*found, data));
      ResumePass(context, command_buffer);
   }
   LUMA_COUNT(PushedDescriptors, found->count)
   const void* const patched = patch.GetTemplateData(*found, data);
   Vk::OnPushDescriptors(*context.dispatch, command_buffer, found->bind_point, layout, set, *found, data, patch.GetSelection());
   return patched;
}
} // namespace

void VKAPI_CALL DetourCmdBindPipeline(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline)
{
   PassToHandler<&DeviceFunctions::CmdBindPipeline, &Handlers::Vulkan::CmdBindPipeline>(command_buffer, bind_point, pipeline);
}

void VKAPI_CALL DetourCmdBindShadersEXT(VkCommandBuffer command_buffer, uint32_t count, const VkShaderStageFlagBits* stages, const VkShaderEXT* shaders)
{
   PassToHandler<&DeviceFunctions::CmdBindShadersEXT, &Handlers::Vulkan::CmdBindShadersEXT>(command_buffer, count, stages, shaders);
}

// One that binds the game's descriptors, which can unbind Luma's set: sets above the bound one only stay when the ones up to it were bound with
// a compatible layout. `change` gives the call the images of `live`, the last argument is what follows it, and gives the call Luma's samplers with `patch`.
#define LUMA_DESCRIPTOR_DETOUR(name, parameters, arguments, change, ...)   \
   void VKAPI_CALL Detour##name parameters                                 \
   {                                                                       \
      LUMA_CONTEXT(command_buffer)                                         \
      Live::Call live(context.dispatch, context.followed, command_buffer); \
      live.change;                                                         \
      LUMA_EVENT(name, LUMA_UNWRAP arguments)                              \
      SamplerPatch patch(context.dispatch, context.followed);              \
      LUMA_FOLLOW(__VA_ARGS__)                                             \
      context->functions.name arguments;                                   \
      if (context.from_game)                                               \
         Variants::OnBindSets(*context.dispatch, command_buffer);          \
   }

LUMA_DESCRIPTOR_DETOUR(CmdBindDescriptorSets,
   (VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet* sets,
      uint32_t offset_count, const uint32_t* offsets),
   (command_buffer, bind_point, layout, first, count, sets, offset_count, offsets), Sets(count, sets),
   LUMA_COUNT(SetBinds, count)
      const std::span<const VkDescriptorSet>
         bound = patch.GetSets(command_buffer, {sets, count});
   Vk::OnBindSets(*context.dispatch, command_buffer, bind_point, layout, first, {sets, count}, bound, {offsets, offset_count});
   sets = bound.data())
LUMA_DESCRIPTOR_DETOUR(CmdPushDescriptorSet,
   (VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, uint32_t count, const VkWriteDescriptorSet* writes),
   (command_buffer, bind_point, layout, set, count, writes), Writes(count, writes),
   LUMA_COUNT(PushedDescriptors, count)
      const VkWriteDescriptorSet* const patched = patch.GetWrites({writes, count}).data();
   Vk::OnPushDescriptors(*context.dispatch, command_buffer, bind_point, layout, set, {writes, count}, patch.GetSelection());
   writes = patched)
LUMA_DESCRIPTOR_DETOUR(CmdBindDescriptorSets2, (VkCommandBuffer command_buffer, const VkBindDescriptorSetsInfoKHR* info), (command_buffer, info), Sets(info),
   const VkBindDescriptorSetsInfoKHR* bound = patch.GetSets(command_buffer, *info);
   ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) {
      LUMA_COUNT(SetBinds, info->descriptorSetCount)
      Vk::OnBindSets(*context.dispatch, command_buffer, bind_point, info->layout, info->firstSet, {info->pDescriptorSets, info->descriptorSetCount},
         {bound->pDescriptorSets, bound->descriptorSetCount}, {info->pDynamicOffsets, info->dynamicOffsetCount});
   });
   info = bound)
LUMA_DESCRIPTOR_DETOUR(CmdPushDescriptorSet2, (VkCommandBuffer command_buffer, const VkPushDescriptorSetInfoKHR* info), (command_buffer, info), Writes(info),
   const VkPushDescriptorSetInfoKHR* const patched = patch.GetPush(*info);
   ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) {
      LUMA_COUNT(PushedDescriptors, info->descriptorWriteCount)
      Vk::OnPushDescriptors(*context.dispatch, command_buffer, bind_point, info->layout, info->set, {info->pDescriptorWrites, info->descriptorWriteCount}, patch.GetSelection());
   });
   info = patched)
LUMA_DESCRIPTOR_DETOUR(CmdPushDescriptorSetWithTemplate,
   (VkCommandBuffer command_buffer, VkDescriptorUpdateTemplate update_template, VkPipelineLayout layout, uint32_t set, const void* data),
   (command_buffer, update_template, layout, set, data), TemplateData(update_template, data), data = PushWithTemplate(context, patch, command_buffer, update_template, layout, set, data))
LUMA_DESCRIPTOR_DETOUR(CmdPushDescriptorSetWithTemplate2, (VkCommandBuffer command_buffer, const VkPushDescriptorSetWithTemplateInfoKHR* info), (command_buffer, info), TemplateData(info),
   VkPushDescriptorSetWithTemplateInfoKHR& push = patch.template_push;
   push = *info;
   push.pData = PushWithTemplate(context, patch, command_buffer, info->descriptorUpdateTemplate, info->layout, info->set, info->pData);
   info = &push)
#undef LUMA_DESCRIPTOR_DETOUR

// The same without images
#define LUMA_BIND_DETOUR(name, parameters, arguments, ...)        \
   void VKAPI_CALL Detour##name parameters                        \
   {                                                              \
      LUMA_CONTEXT(command_buffer)                                \
      LUMA_EVENT(name, LUMA_UNWRAP arguments)                     \
      LUMA_FOLLOW(__VA_ARGS__)                                    \
      context->functions.name arguments;                          \
      if (context.from_game)                                      \
         Variants::OnBindSets(*context.dispatch, command_buffer); \
   }

LUMA_BIND_DETOUR(CmdBindDescriptorBuffersEXT, (VkCommandBuffer command_buffer, uint32_t count, const VkDescriptorBufferBindingInfoEXT* buffers),
   (command_buffer, count, buffers), Vk::OnBindDescriptorBuffers(*context.dispatch, command_buffer, {buffers, count}))
LUMA_BIND_DETOUR(CmdSetDescriptorBufferOffsetsEXT,
   (VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const uint32_t* buffers, const VkDeviceSize* offsets),
   (command_buffer, bind_point, layout, first, count, buffers, offsets),
   LUMA_COUNT(DescriptorBufferOffsets, count)
      Vk::OnSetDescriptorBufferOffsets(*context.dispatch, command_buffer, bind_point, layout, first, {buffers, count}, offsets))
LUMA_BIND_DETOUR(CmdSetDescriptorBufferOffsets2EXT, (VkCommandBuffer command_buffer, const VkSetDescriptorBufferOffsetsInfoEXT* info), (command_buffer, info), const auto follow = [&](VkPipelineBindPoint bind_point) {
      LUMA_COUNT(DescriptorBufferOffsets, info->setCount)
      Vk::OnSetDescriptorBufferOffsets(*context.dispatch, command_buffer, bind_point, info->layout, info->firstSet, {info->pBufferIndices, info->setCount}, info->pOffsets); }; ForEachBindPoint(info->stageFlags, follow); if (Vk::HasRayStages(*context.dispatch, info->stageFlags)) follow(VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR))
LUMA_BIND_DETOUR(CmdBindDescriptorBufferEmbeddedSamplersEXT, (VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set),
   (command_buffer, bind_point, layout, set), Vk::OnBindEmbeddedSamplers(*context.dispatch, command_buffer, bind_point, layout, set))
LUMA_BIND_DETOUR(CmdBindDescriptorBufferEmbeddedSamplers2EXT, (VkCommandBuffer command_buffer, const VkBindDescriptorBufferEmbeddedSamplersInfoEXT* info), (command_buffer, info),
   ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) { Vk::OnBindEmbeddedSamplers(*context.dispatch, command_buffer, bind_point, info->layout, info->set); }))
#undef LUMA_BIND_DETOUR

void VKAPI_CALL DetourCmdPushDataEXT(VkCommandBuffer command_buffer, const VkPushDataInfoEXT* info)
{
   LUMA_CONTEXT(command_buffer)
   LUMA_EVENT(CmdPushDataEXT, command_buffer, info)
   LUMA_FOLLOW(LUMA_COUNT(PushConstants, 1) Vk::OnPushData(*context.dispatch, command_buffer, info->offset, {static_cast<const std::byte*>(info->data.address), info->data.size}))
   context->functions.CmdPushDataEXT(command_buffer, info);
   if (context.from_game)
      Variants::OnPushData(*context.dispatch, command_buffer, info->offset, {static_cast<const std::byte*>(info->data.address), info->data.size});
}

// The game's heap with Luma's end
#define LUMA_HEAP_DETOUR(name, heap, has_samplers)                                                                                 \
   void VKAPI_CALL Detour##name(VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info)                                     \
   {                                                                                                                               \
      LUMA_CONTEXT(command_buffer)                                                                                                 \
      LUMA_EVENT(name, command_buffer, info)                                                                                       \
      const VkBindHeapInfoEXT bound = context.followed ? HeapTail::Extend(*context.dispatch, HeapTail::Heap::heap, *info) : *info; \
      LUMA_FOLLOW(Vk::OnBindHeap(*context.dispatch, command_buffer, has_samplers, bound))                                          \
      context->functions.name(command_buffer, &bound);                                                                             \
   }

LUMA_HEAP_DETOUR(CmdBindResourceHeapEXT, Resources, false)
LUMA_HEAP_DETOUR(CmdBindSamplerHeapEXT, Samplers, true)
#undef LUMA_HEAP_DETOUR
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
