#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanStateHooks.cpp: push constants, dynamic states, vertex and index buffers, and queries

namespace Luma {
namespace Handlers {
namespace Vulkan {
void PreCmdPushConstants(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* values);
void PreCmdPushConstants2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkPushConstantsInfoKHR* info);
void PreCmdSetViewport(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkViewport*& viewports);
void PreCmdSetScissor(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkRect2D*& scissors);
void PreCmdSetViewportWithCount(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkViewport*& viewports);
void PreCmdSetScissorWithCount(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkRect2D*& scissors);
void PreCmdSetStencilReference(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t reference);
void PreCmdSetStencilCompareMask(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask);
void PreCmdSetStencilWriteMask(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask);
void PreCmdSetStencilOp(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkStencilFaceFlags faces, VkStencilOp fail, VkStencilOp pass, VkStencilOp depth_fail, VkCompareOp compare);
void PreCmdSetStencilTestEnable(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetDepthTestEnable(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetDepthWriteEnable(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetDepthCompareOp(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCompareOp compare);
void PreCmdSetDepthBiasEnable(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetDepthBias(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, float constant, float clamp, float slope);
void PreCmdSetDepthBias2EXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDepthBiasInfoEXT* info);
void PreCmdSetLineWidth(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, float width);
void PreCmdSetCullMode(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCullModeFlags mode);
void PreCmdSetFrontFace(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkFrontFace face);
void PreCmdSetPrimitiveTopology(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPrimitiveTopology topology);
void PreCmdSetPolygonModeEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPolygonMode mode);
void PreCmdSetBlendConstants(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const float* constants);
void PreCmdSetColorBlendEnableEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBool32* enables);
void PreCmdSetColorWriteMaskEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorComponentFlags* masks);
void PreCmdSetColorBlendEquationEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorBlendEquationEXT* equations);
void PreCmdSetRasterizerDiscardEnable(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetPrimitiveRestartEnable(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetDepthBoundsTestEnable(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetDepthBounds(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, float min, float max);
void PreCmdSetPatchControlPointsEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count);
void PreCmdSetLogicOpEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkLogicOp op);
void PreCmdSetTessellationDomainOriginEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkTessellationDomainOrigin origin);
void PreCmdSetDepthClampEnableEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetRasterizationSamplesEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSampleCountFlagBits samples);
void PreCmdSetAlphaToCoverageEnableEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetAlphaToOneEnableEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetLogicOpEnableEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetRasterizationStreamEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t stream);
void PreCmdSetDepthClipEnableEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetSampleLocationsEnableEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetProvokingVertexModeEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkProvokingVertexModeEXT mode);
void PreCmdSetLineRasterizationModeEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkLineRasterizationModeEXT mode);
void PreCmdSetLineStippleEnableEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetDepthClipNegativeOneToOneEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable);
void PreCmdSetSampleMaskEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkSampleCountFlagBits samples, const VkSampleMask* values);
void PreCmdSetSampleLocationsEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkSampleLocationsInfoEXT* info);
void PreCmdSetVertexInputEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t binding_count, const VkVertexInputBindingDescription2EXT* bindings, uint32_t attribute_count, const VkVertexInputAttributeDescription2EXT* attributes);
void PreCmdBindVertexBuffers2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize* strides);
void PreCmdBindVertexBuffers(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets);
void PreCmdBindIndexBuffer(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType type);
void PreCmdBindIndexBuffer2(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkIndexType type);
void PreCmdBeginQuery(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags);
void PreCmdBeginQueryIndexedEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags, uint32_t index);
void PostCmdEndQuery(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query);
void PostCmdEndQueryIndexedEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, uint32_t index);
void PreCmdBeginConditionalRenderingEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkConditionalRenderingBeginInfoEXT* info);
void PostCmdEndConditionalRenderingEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void PreCmdBeginTransformFeedbackEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets);
void PostCmdEndTransformFeedbackEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets);
void PreCmdSetRenderingAttachmentLocations(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingAttachmentLocationInfoKHR* info);
void PreCmdSetRenderingInputAttachmentIndices(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkRenderingInputAttachmentIndexInfoKHR* info);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
