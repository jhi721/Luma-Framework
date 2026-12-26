#include "Handlers/Vulkan/VulkanStateHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
void VKAPI_CALL DetourCmdPushConstants(VkCommandBuffer command_buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* values)
{
   HandleBefore<&DeviceFunctions::CmdPushConstants, &Handlers::Vulkan::PreCmdPushConstants>(command_buffer, layout, stages, offset, size, values);
}

void VKAPI_CALL DetourCmdPushConstants2(VkCommandBuffer command_buffer, const VkPushConstantsInfoKHR* info)
{
   HandleBefore<&DeviceFunctions::CmdPushConstants2, &Handlers::Vulkan::PreCmdPushConstants2>(command_buffer, info);
}

void VKAPI_CALL DetourCmdSetViewport(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkViewport* viewports)
{
   HandleBefore<&DeviceFunctions::CmdSetViewport, &Handlers::Vulkan::PreCmdSetViewport>(command_buffer, first, count, viewports);
}

void VKAPI_CALL DetourCmdSetScissor(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkRect2D* scissors)
{
   HandleBefore<&DeviceFunctions::CmdSetScissor, &Handlers::Vulkan::PreCmdSetScissor>(command_buffer, first, count, scissors);
}

void VKAPI_CALL DetourCmdSetViewportWithCount(VkCommandBuffer command_buffer, uint32_t count, const VkViewport* viewports)
{
   HandleBefore<&DeviceFunctions::CmdSetViewportWithCount, &Handlers::Vulkan::PreCmdSetViewportWithCount>(command_buffer, count, viewports);
}

void VKAPI_CALL DetourCmdSetScissorWithCount(VkCommandBuffer command_buffer, uint32_t count, const VkRect2D* scissors)
{
   HandleBefore<&DeviceFunctions::CmdSetScissorWithCount, &Handlers::Vulkan::PreCmdSetScissorWithCount>(command_buffer, count, scissors);
}

void VKAPI_CALL DetourCmdSetStencilReference(VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t reference)
{
   HandleBefore<&DeviceFunctions::CmdSetStencilReference, &Handlers::Vulkan::PreCmdSetStencilReference>(command_buffer, faces, reference);
}

void VKAPI_CALL DetourCmdSetStencilCompareMask(VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask)
{
   HandleBefore<&DeviceFunctions::CmdSetStencilCompareMask, &Handlers::Vulkan::PreCmdSetStencilCompareMask>(command_buffer, faces, mask);
}

void VKAPI_CALL DetourCmdSetStencilWriteMask(VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t mask)
{
   HandleBefore<&DeviceFunctions::CmdSetStencilWriteMask, &Handlers::Vulkan::PreCmdSetStencilWriteMask>(command_buffer, faces, mask);
}

void VKAPI_CALL DetourCmdSetStencilOp(VkCommandBuffer command_buffer, VkStencilFaceFlags faces, VkStencilOp fail, VkStencilOp pass, VkStencilOp depth_fail, VkCompareOp compare)
{
   HandleBefore<&DeviceFunctions::CmdSetStencilOp, &Handlers::Vulkan::PreCmdSetStencilOp>(command_buffer, faces, fail, pass, depth_fail, compare);
}

void VKAPI_CALL DetourCmdSetStencilTestEnable(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetStencilTestEnable, &Handlers::Vulkan::PreCmdSetStencilTestEnable>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetDepthTestEnable(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthTestEnable, &Handlers::Vulkan::PreCmdSetDepthTestEnable>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetDepthWriteEnable(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthWriteEnable, &Handlers::Vulkan::PreCmdSetDepthWriteEnable>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetDepthCompareOp(VkCommandBuffer command_buffer, VkCompareOp compare)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthCompareOp, &Handlers::Vulkan::PreCmdSetDepthCompareOp>(command_buffer, compare);
}

void VKAPI_CALL DetourCmdSetDepthBiasEnable(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthBiasEnable, &Handlers::Vulkan::PreCmdSetDepthBiasEnable>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetDepthBias(VkCommandBuffer command_buffer, float constant, float clamp, float slope)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthBias, &Handlers::Vulkan::PreCmdSetDepthBias>(command_buffer, constant, clamp, slope);
}

void VKAPI_CALL DetourCmdSetDepthBias2EXT(VkCommandBuffer command_buffer, const VkDepthBiasInfoEXT* info)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthBias2EXT, &Handlers::Vulkan::PreCmdSetDepthBias2EXT>(command_buffer, info);
}

void VKAPI_CALL DetourCmdSetLineWidth(VkCommandBuffer command_buffer, float width)
{
   HandleBefore<&DeviceFunctions::CmdSetLineWidth, &Handlers::Vulkan::PreCmdSetLineWidth>(command_buffer, width);
}

void VKAPI_CALL DetourCmdSetCullMode(VkCommandBuffer command_buffer, VkCullModeFlags mode)
{
   HandleBefore<&DeviceFunctions::CmdSetCullMode, &Handlers::Vulkan::PreCmdSetCullMode>(command_buffer, mode);
}

void VKAPI_CALL DetourCmdSetFrontFace(VkCommandBuffer command_buffer, VkFrontFace face)
{
   HandleBefore<&DeviceFunctions::CmdSetFrontFace, &Handlers::Vulkan::PreCmdSetFrontFace>(command_buffer, face);
}

void VKAPI_CALL DetourCmdSetPrimitiveTopology(VkCommandBuffer command_buffer, VkPrimitiveTopology topology)
{
   HandleBefore<&DeviceFunctions::CmdSetPrimitiveTopology, &Handlers::Vulkan::PreCmdSetPrimitiveTopology>(command_buffer, topology);
}

void VKAPI_CALL DetourCmdSetPolygonModeEXT(VkCommandBuffer command_buffer, VkPolygonMode mode)
{
   HandleBefore<&DeviceFunctions::CmdSetPolygonModeEXT, &Handlers::Vulkan::PreCmdSetPolygonModeEXT>(command_buffer, mode);
}

void VKAPI_CALL DetourCmdSetBlendConstants(VkCommandBuffer command_buffer, const float constants[4])
{
   HandleBefore<&DeviceFunctions::CmdSetBlendConstants, &Handlers::Vulkan::PreCmdSetBlendConstants>(command_buffer, constants);
}

void VKAPI_CALL DetourCmdSetColorBlendEnableEXT(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBool32* enables)
{
   HandleBefore<&DeviceFunctions::CmdSetColorBlendEnableEXT, &Handlers::Vulkan::PreCmdSetColorBlendEnableEXT>(command_buffer, first, count, enables);
}

void VKAPI_CALL DetourCmdSetColorWriteMaskEXT(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorComponentFlags* masks)
{
   HandleBefore<&DeviceFunctions::CmdSetColorWriteMaskEXT, &Handlers::Vulkan::PreCmdSetColorWriteMaskEXT>(command_buffer, first, count, masks);
}

void VKAPI_CALL DetourCmdSetColorBlendEquationEXT(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorBlendEquationEXT* equations)
{
   HandleBefore<&DeviceFunctions::CmdSetColorBlendEquationEXT, &Handlers::Vulkan::PreCmdSetColorBlendEquationEXT>(command_buffer, first, count, equations);
}

void VKAPI_CALL DetourCmdSetRasterizerDiscardEnable(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetRasterizerDiscardEnable, &Handlers::Vulkan::PreCmdSetRasterizerDiscardEnable>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetPrimitiveRestartEnable(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetPrimitiveRestartEnable, &Handlers::Vulkan::PreCmdSetPrimitiveRestartEnable>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetDepthBoundsTestEnable(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthBoundsTestEnable, &Handlers::Vulkan::PreCmdSetDepthBoundsTestEnable>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetDepthBounds(VkCommandBuffer command_buffer, float min, float max)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthBounds, &Handlers::Vulkan::PreCmdSetDepthBounds>(command_buffer, min, max);
}

void VKAPI_CALL DetourCmdSetPatchControlPointsEXT(VkCommandBuffer command_buffer, uint32_t count)
{
   HandleBefore<&DeviceFunctions::CmdSetPatchControlPointsEXT, &Handlers::Vulkan::PreCmdSetPatchControlPointsEXT>(command_buffer, count);
}

void VKAPI_CALL DetourCmdSetLogicOpEXT(VkCommandBuffer command_buffer, VkLogicOp op)
{
   HandleBefore<&DeviceFunctions::CmdSetLogicOpEXT, &Handlers::Vulkan::PreCmdSetLogicOpEXT>(command_buffer, op);
}

void VKAPI_CALL DetourCmdSetTessellationDomainOriginEXT(VkCommandBuffer command_buffer, VkTessellationDomainOrigin origin)
{
   HandleBefore<&DeviceFunctions::CmdSetTessellationDomainOriginEXT, &Handlers::Vulkan::PreCmdSetTessellationDomainOriginEXT>(command_buffer, origin);
}

void VKAPI_CALL DetourCmdSetDepthClampEnableEXT(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthClampEnableEXT, &Handlers::Vulkan::PreCmdSetDepthClampEnableEXT>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetRasterizationSamplesEXT(VkCommandBuffer command_buffer, VkSampleCountFlagBits samples)
{
   HandleBefore<&DeviceFunctions::CmdSetRasterizationSamplesEXT, &Handlers::Vulkan::PreCmdSetRasterizationSamplesEXT>(command_buffer, samples);
}

void VKAPI_CALL DetourCmdSetAlphaToCoverageEnableEXT(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetAlphaToCoverageEnableEXT, &Handlers::Vulkan::PreCmdSetAlphaToCoverageEnableEXT>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetAlphaToOneEnableEXT(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetAlphaToOneEnableEXT, &Handlers::Vulkan::PreCmdSetAlphaToOneEnableEXT>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetLogicOpEnableEXT(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetLogicOpEnableEXT, &Handlers::Vulkan::PreCmdSetLogicOpEnableEXT>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetRasterizationStreamEXT(VkCommandBuffer command_buffer, uint32_t stream)
{
   HandleBefore<&DeviceFunctions::CmdSetRasterizationStreamEXT, &Handlers::Vulkan::PreCmdSetRasterizationStreamEXT>(command_buffer, stream);
}

void VKAPI_CALL DetourCmdSetDepthClipEnableEXT(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthClipEnableEXT, &Handlers::Vulkan::PreCmdSetDepthClipEnableEXT>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetSampleLocationsEnableEXT(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetSampleLocationsEnableEXT, &Handlers::Vulkan::PreCmdSetSampleLocationsEnableEXT>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetProvokingVertexModeEXT(VkCommandBuffer command_buffer, VkProvokingVertexModeEXT mode)
{
   HandleBefore<&DeviceFunctions::CmdSetProvokingVertexModeEXT, &Handlers::Vulkan::PreCmdSetProvokingVertexModeEXT>(command_buffer, mode);
}

void VKAPI_CALL DetourCmdSetLineRasterizationModeEXT(VkCommandBuffer command_buffer, VkLineRasterizationModeEXT mode)
{
   HandleBefore<&DeviceFunctions::CmdSetLineRasterizationModeEXT, &Handlers::Vulkan::PreCmdSetLineRasterizationModeEXT>(command_buffer, mode);
}

void VKAPI_CALL DetourCmdSetLineStippleEnableEXT(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetLineStippleEnableEXT, &Handlers::Vulkan::PreCmdSetLineStippleEnableEXT>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetDepthClipNegativeOneToOneEXT(VkCommandBuffer command_buffer, VkBool32 enable)
{
   HandleBefore<&DeviceFunctions::CmdSetDepthClipNegativeOneToOneEXT, &Handlers::Vulkan::PreCmdSetDepthClipNegativeOneToOneEXT>(command_buffer, enable);
}

void VKAPI_CALL DetourCmdSetSampleMaskEXT(VkCommandBuffer command_buffer, VkSampleCountFlagBits samples, const VkSampleMask* values)
{
   HandleBefore<&DeviceFunctions::CmdSetSampleMaskEXT, &Handlers::Vulkan::PreCmdSetSampleMaskEXT>(command_buffer, samples, values);
}

void VKAPI_CALL DetourCmdSetSampleLocationsEXT(VkCommandBuffer command_buffer, const VkSampleLocationsInfoEXT* info)
{
   HandleBefore<&DeviceFunctions::CmdSetSampleLocationsEXT, &Handlers::Vulkan::PreCmdSetSampleLocationsEXT>(command_buffer, info);
}

void VKAPI_CALL DetourCmdSetVertexInputEXT(VkCommandBuffer command_buffer, uint32_t binding_count, const VkVertexInputBindingDescription2EXT* bindings, uint32_t attribute_count, const VkVertexInputAttributeDescription2EXT* attributes)
{
   HandleBefore<&DeviceFunctions::CmdSetVertexInputEXT, &Handlers::Vulkan::PreCmdSetVertexInputEXT>(command_buffer, binding_count, bindings, attribute_count, attributes);
}

void VKAPI_CALL DetourCmdBindVertexBuffers2(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize* strides)
{
   HandleBefore<&DeviceFunctions::CmdBindVertexBuffers2, &Handlers::Vulkan::PreCmdBindVertexBuffers2>(command_buffer, first, count, buffers, offsets, sizes, strides);
}

void VKAPI_CALL DetourCmdBindVertexBuffers(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets)
{
   HandleBefore<&DeviceFunctions::CmdBindVertexBuffers, &Handlers::Vulkan::PreCmdBindVertexBuffers>(command_buffer, first, count, buffers, offsets);
}

void VKAPI_CALL DetourCmdBindIndexBuffer(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
{
   HandleBefore<&DeviceFunctions::CmdBindIndexBuffer, &Handlers::Vulkan::PreCmdBindIndexBuffer>(command_buffer, buffer, offset, type);
}

void VKAPI_CALL DetourCmdBindIndexBuffer2(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkIndexType type)
{
   HandleBefore<&DeviceFunctions::CmdBindIndexBuffer2, &Handlers::Vulkan::PreCmdBindIndexBuffer2>(command_buffer, buffer, offset, size, type);
}

void VKAPI_CALL DetourCmdBeginQuery(VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags)
{
   HandleBefore<&DeviceFunctions::CmdBeginQuery, &Handlers::Vulkan::PreCmdBeginQuery>(command_buffer, pool, query, flags);
}

void VKAPI_CALL DetourCmdBeginQueryIndexedEXT(VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags, uint32_t index)
{
   HandleBefore<&DeviceFunctions::CmdBeginQueryIndexedEXT, &Handlers::Vulkan::PreCmdBeginQueryIndexedEXT>(command_buffer, pool, query, flags, index);
}

void VKAPI_CALL DetourCmdEndQuery(VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query)
{
   HandleAfter<&DeviceFunctions::CmdEndQuery, &Handlers::Vulkan::PostCmdEndQuery>(command_buffer, pool, query);
}

void VKAPI_CALL DetourCmdEndQueryIndexedEXT(VkCommandBuffer command_buffer, VkQueryPool pool, uint32_t query, uint32_t index)
{
   HandleAfter<&DeviceFunctions::CmdEndQueryIndexedEXT, &Handlers::Vulkan::PostCmdEndQueryIndexedEXT>(command_buffer, pool, query, index);
}

void VKAPI_CALL DetourCmdBeginConditionalRenderingEXT(VkCommandBuffer command_buffer, const VkConditionalRenderingBeginInfoEXT* info)
{
   HandleBefore<&DeviceFunctions::CmdBeginConditionalRenderingEXT, &Handlers::Vulkan::PreCmdBeginConditionalRenderingEXT>(command_buffer, info);
}

void VKAPI_CALL DetourCmdEndConditionalRenderingEXT(VkCommandBuffer command_buffer)
{
   HandleAfter<&DeviceFunctions::CmdEndConditionalRenderingEXT, &Handlers::Vulkan::PostCmdEndConditionalRenderingEXT>(command_buffer);
}

void VKAPI_CALL DetourCmdBeginTransformFeedbackEXT(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets)
{
   HandleBefore<&DeviceFunctions::CmdBeginTransformFeedbackEXT, &Handlers::Vulkan::PreCmdBeginTransformFeedbackEXT>(command_buffer, first, count, buffers, offsets);
}

void VKAPI_CALL DetourCmdEndTransformFeedbackEXT(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets)
{
   HandleAfter<&DeviceFunctions::CmdEndTransformFeedbackEXT, &Handlers::Vulkan::PostCmdEndTransformFeedbackEXT>(command_buffer, first, count, buffers, offsets);
}

void VKAPI_CALL DetourCmdSetRenderingAttachmentLocations(VkCommandBuffer command_buffer, const VkRenderingAttachmentLocationInfoKHR* info)
{
   HandleBefore<&DeviceFunctions::CmdSetRenderingAttachmentLocations, &Handlers::Vulkan::PreCmdSetRenderingAttachmentLocations>(command_buffer, info);
}

void VKAPI_CALL DetourCmdSetRenderingInputAttachmentIndices(VkCommandBuffer command_buffer, const VkRenderingInputAttachmentIndexInfoKHR* info)
{
   HandleBefore<&DeviceFunctions::CmdSetRenderingInputAttachmentIndices, &Handlers::Vulkan::PreCmdSetRenderingInputAttachmentIndices>(command_buffer, info);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
