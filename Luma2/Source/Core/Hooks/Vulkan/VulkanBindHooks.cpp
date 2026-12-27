#include "Handlers/Vulkan/VulkanBindHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
void VKAPI_CALL DetourCmdBindPipeline(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline)
{
   PassToHandler<&DeviceFunctions::CmdBindPipeline, &Handlers::Vulkan::CmdBindPipeline>(command_buffer, bind_point, pipeline);
}

void VKAPI_CALL DetourCmdBindShadersEXT(VkCommandBuffer command_buffer, uint32_t count, const VkShaderStageFlagBits* stages, const VkShaderEXT* shaders)
{
   PassToHandler<&DeviceFunctions::CmdBindShadersEXT, &Handlers::Vulkan::CmdBindShadersEXT>(command_buffer, count, stages, shaders);
}

void VKAPI_CALL DetourCmdBindDescriptorSets(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet* sets, uint32_t offset_count, const uint32_t* offsets)
{
   PassToHandler<&DeviceFunctions::CmdBindDescriptorSets, &Handlers::Vulkan::CmdBindDescriptorSets>(command_buffer, bind_point, layout, first, count, sets, offset_count, offsets);
}

void VKAPI_CALL DetourCmdPushDescriptorSet(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, uint32_t count, const VkWriteDescriptorSet* writes)
{
   PassToHandler<&DeviceFunctions::CmdPushDescriptorSet, &Handlers::Vulkan::CmdPushDescriptorSet>(command_buffer, bind_point, layout, set, count, writes);
}

void VKAPI_CALL DetourCmdBindDescriptorSets2(VkCommandBuffer command_buffer, const VkBindDescriptorSetsInfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdBindDescriptorSets2, &Handlers::Vulkan::CmdBindDescriptorSets2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdPushDescriptorSet2(VkCommandBuffer command_buffer, const VkPushDescriptorSetInfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdPushDescriptorSet2, &Handlers::Vulkan::CmdPushDescriptorSet2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdPushDescriptorSetWithTemplate(VkCommandBuffer command_buffer, VkDescriptorUpdateTemplate update_template, VkPipelineLayout layout, uint32_t set, const void* data)
{
   PassToHandler<&DeviceFunctions::CmdPushDescriptorSetWithTemplate, &Handlers::Vulkan::CmdPushDescriptorSetWithTemplate>(command_buffer, update_template, layout, set, data);
}

void VKAPI_CALL DetourCmdPushDescriptorSetWithTemplate2(VkCommandBuffer command_buffer, const VkPushDescriptorSetWithTemplateInfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdPushDescriptorSetWithTemplate2, &Handlers::Vulkan::CmdPushDescriptorSetWithTemplate2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdBindDescriptorBuffersEXT(VkCommandBuffer command_buffer, uint32_t count, const VkDescriptorBufferBindingInfoEXT* buffers)
{
   PassToHandler<&DeviceFunctions::CmdBindDescriptorBuffersEXT, &Handlers::Vulkan::CmdBindDescriptorBuffersEXT>(command_buffer, count, buffers);
}

void VKAPI_CALL DetourCmdSetDescriptorBufferOffsetsEXT(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const uint32_t* buffers, const VkDeviceSize* offsets)
{
   PassToHandler<&DeviceFunctions::CmdSetDescriptorBufferOffsetsEXT, &Handlers::Vulkan::CmdSetDescriptorBufferOffsetsEXT>(command_buffer, bind_point, layout, first, count, buffers, offsets);
}

void VKAPI_CALL DetourCmdSetDescriptorBufferOffsets2EXT(VkCommandBuffer command_buffer, const VkSetDescriptorBufferOffsetsInfoEXT* info)
{
   PassToHandler<&DeviceFunctions::CmdSetDescriptorBufferOffsets2EXT, &Handlers::Vulkan::CmdSetDescriptorBufferOffsets2EXT>(command_buffer, info);
}

void VKAPI_CALL DetourCmdBindDescriptorBufferEmbeddedSamplersEXT(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set)
{
   PassToHandler<&DeviceFunctions::CmdBindDescriptorBufferEmbeddedSamplersEXT, &Handlers::Vulkan::CmdBindDescriptorBufferEmbeddedSamplersEXT>(command_buffer, bind_point, layout, set);
}

void VKAPI_CALL DetourCmdBindDescriptorBufferEmbeddedSamplers2EXT(VkCommandBuffer command_buffer, const VkBindDescriptorBufferEmbeddedSamplersInfoEXT* info)
{
   PassToHandler<&DeviceFunctions::CmdBindDescriptorBufferEmbeddedSamplers2EXT, &Handlers::Vulkan::CmdBindDescriptorBufferEmbeddedSamplers2EXT>(command_buffer, info);
}

void VKAPI_CALL DetourCmdPushDataEXT(VkCommandBuffer command_buffer, const VkPushDataInfoEXT* info)
{
   PassToHandler<&DeviceFunctions::CmdPushDataEXT, &Handlers::Vulkan::CmdPushDataEXT>(command_buffer, info);
}

void VKAPI_CALL DetourCmdBindResourceHeapEXT(VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info)
{
   PassToHandler<&DeviceFunctions::CmdBindResourceHeapEXT, &Handlers::Vulkan::CmdBindResourceHeapEXT>(command_buffer, info);
}

void VKAPI_CALL DetourCmdBindSamplerHeapEXT(VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info)
{
   PassToHandler<&DeviceFunctions::CmdBindSamplerHeapEXT, &Handlers::Vulkan::CmdBindSamplerHeapEXT>(command_buffer, info);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
