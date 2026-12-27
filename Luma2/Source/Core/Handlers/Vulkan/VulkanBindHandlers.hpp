#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanBindHooks.cpp: pipelines, shader objects and descriptors

namespace Luma {
namespace Handlers {
namespace Vulkan {
void CmdBindPipeline(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline);
void CmdBindShadersEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkShaderStageFlagBits* stages, const VkShaderEXT* shaders);
void CmdBindDescriptorSets(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet* sets, uint32_t offset_count, const uint32_t* offsets);
void CmdPushDescriptorSet(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, uint32_t count, const VkWriteDescriptorSet* writes);
void CmdBindDescriptorSets2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBindDescriptorSetsInfoKHR* info);
void CmdPushDescriptorSet2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkPushDescriptorSetInfoKHR* info);
void CmdPushDescriptorSetWithTemplate(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkDescriptorUpdateTemplate update_template, VkPipelineLayout layout, uint32_t set, const void* data);
void CmdPushDescriptorSetWithTemplate2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkPushDescriptorSetWithTemplateInfoKHR* info);
void CmdBindDescriptorBuffersEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkDescriptorBufferBindingInfoEXT* buffers);
void CmdSetDescriptorBufferOffsetsEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const uint32_t* buffers, const VkDeviceSize* offsets);
void CmdSetDescriptorBufferOffsets2EXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSetDescriptorBufferOffsetsInfoEXT* info);
void CmdBindDescriptorBufferEmbeddedSamplersEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set);
void CmdBindDescriptorBufferEmbeddedSamplers2EXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBindDescriptorBufferEmbeddedSamplersInfoEXT* info);
void CmdPushDataEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkPushDataInfoEXT* info);
void CmdBindResourceHeapEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info);
void CmdBindSamplerHeapEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
