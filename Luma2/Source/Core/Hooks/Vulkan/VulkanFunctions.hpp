#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include "Hooks/Vulkan/VulkanNewExtensions.hpp"

// The headers are Vulkan 1.3's: what 1.4 took from the extensions, unchanged
#ifndef VK_VERSION_1_4
using PFN_vkMapMemory2 = PFN_vkMapMemory2KHR;
using PFN_vkUnmapMemory2 = PFN_vkUnmapMemory2KHR;
using PFN_vkCmdBindDescriptorSets2 = PFN_vkCmdBindDescriptorSets2KHR;
using PFN_vkCmdBindIndexBuffer2 = PFN_vkCmdBindIndexBuffer2KHR;
using PFN_vkCmdPushConstants2 = PFN_vkCmdPushConstants2KHR;
using PFN_vkCmdPushDescriptorSet = PFN_vkCmdPushDescriptorSetKHR;
using PFN_vkCmdPushDescriptorSet2 = PFN_vkCmdPushDescriptorSet2KHR;
using PFN_vkCmdPushDescriptorSetWithTemplate = PFN_vkCmdPushDescriptorSetWithTemplateKHR;
using PFN_vkCmdSetLineStipple = PFN_vkCmdSetLineStippleKHR;
using PFN_vkCmdPushDescriptorSetWithTemplate2 = PFN_vkCmdPushDescriptorSetWithTemplate2KHR;
using PFN_vkCmdSetRenderingAttachmentLocations = PFN_vkCmdSetRenderingAttachmentLocationsKHR;
using PFN_vkCmdSetRenderingInputAttachmentIndices = PFN_vkCmdSetRenderingInputAttachmentIndicesKHR;
#endif

using PFN_vkCmdEndRendering2 = PFN_vkCmdEndRendering2KHR;

// The device functions hooked on request: X(Function, name without "vk"), those of Vulkan 1.0 first, then the ones 1.1 to 1.4 added. An
// extension's name of one (vkCmdBeginRenderingKHR) is the same function.
// clang-format off
#define LUMA_VULKAN_HOOKED_FUNCTIONS(X) \
   X(ShaderModule, CreateShaderModule) \
   X(ShaderModule, DestroyShaderModule) \
   X(Pipeline, CreateGraphicsPipelines) \
   X(Pipeline, CreateComputePipelines) \
   X(Pipeline, DestroyPipeline) \
   X(Resource, CreateImage) \
   X(Resource, DestroyImage) \
   X(Resource, CreateImageView) \
   X(Resource, DestroyImageView) \
   X(Resource, CreateBuffer) \
   X(Resource, DestroyBuffer) \
   X(Resource, CreateBufferView) \
   X(Resource, DestroyBufferView) \
   X(Resource, CreateSampler) \
   X(Resource, DestroySampler) \
   X(Memory, BindBufferMemory) \
   X(Memory, MapMemory) \
   X(Memory, UnmapMemory) \
   X(Memory, FreeMemory) \
   X(Memory, AllocateMemory) \
   X(Descriptor, CreateDescriptorSetLayout) \
   X(Descriptor, DestroyDescriptorSetLayout) \
   X(Descriptor, AllocateDescriptorSets) \
   X(Descriptor, FreeDescriptorSets) \
   X(Descriptor, ResetDescriptorPool) \
   X(Descriptor, DestroyDescriptorPool) \
   X(Descriptor, UpdateDescriptorSets) \
   X(Descriptor, CreatePipelineLayout) \
   X(Descriptor, DestroyPipelineLayout) \
   X(RenderPass, CreateRenderPass) \
   X(RenderPass, DestroyRenderPass) \
   X(RenderPass, CreateFramebuffer) \
   X(RenderPass, DestroyFramebuffer) \
   X(RenderPass, CmdBeginRenderPass) \
   X(RenderPass, CmdNextSubpass) \
   X(RenderPass, CmdEndRenderPass) \
   X(CommandBuffer, CreateCommandPool) \
   X(CommandBuffer, AllocateCommandBuffers) \
   X(CommandBuffer, FreeCommandBuffers) \
   X(CommandBuffer, DestroyCommandPool) \
   X(CommandBuffer, BeginCommandBuffer) \
   X(CommandBuffer, EndCommandBuffer) \
   X(CommandBuffer, ResetCommandBuffer) \
   X(CommandBuffer, ResetCommandPool) \
   X(CommandBuffer, CmdExecuteCommands) \
   X(Queue, QueueSubmit) \
   X(Queue, QueueBindSparse) \
   X(Queue, QueueWaitIdle) \
   X(State, CmdBindPipeline) \
   X(State, CmdBindDescriptorSets) \
   X(State, CmdPushConstants) \
   X(State, CmdBindVertexBuffers) \
   X(State, CmdBindIndexBuffer) \
   X(State, CmdSetViewport) \
   X(State, CmdSetScissor) \
   X(State, CmdSetBlendConstants) \
   X(State, CmdSetStencilReference) \
   X(State, CmdSetStencilCompareMask) \
   X(State, CmdSetStencilWriteMask) \
   X(State, CmdSetDepthBias) \
   X(State, CmdSetLineWidth) \
   X(State, CmdSetDepthBounds) \
   X(State, CmdPipelineBarrier) \
   X(State, CmdWaitEvents) \
   X(State, CmdBeginQuery) \
   X(State, CmdEndQuery) \
   X(Draw, CmdDraw) \
   X(Draw, CmdDrawIndexed) \
   X(Draw, CmdDrawIndirect) \
   X(Draw, CmdDrawIndexedIndirect) \
   X(Dispatch, CmdDispatch) \
   X(Dispatch, CmdDispatchIndirect) \
   X(Copy, CmdCopyImage) \
   X(Copy, CmdBlitImage) \
   X(Copy, CmdResolveImage) \
   X(Copy, CmdCopyBuffer) \
   X(Copy, CmdCopyBufferToImage) \
   X(Copy, CmdCopyImageToBuffer) \
   X(Copy, CmdUpdateBuffer) \
   X(Copy, CmdFillBuffer) \
   X(Copy, FlushMappedMemoryRanges) \
   X(Copy, InvalidateMappedMemoryRanges) \
   X(Clear, CmdClearColorImage) \
   X(Clear, CmdClearDepthStencilImage) \
   X(Clear, CmdClearAttachments) \
   X(ShaderModule, GetShaderModuleCreateInfoIdentifierEXT) \
   X(ShaderModule, CreateShadersEXT) \
   X(ShaderModule, DestroyShaderEXT) \
   X(Pipeline, CreateRayTracingPipelinesKHR) \
   X(Pipeline, GetDeferredOperationResultKHR) \
   X(Resource, GetDeviceImageMemoryRequirements) \
   X(Resource, GetDeviceBufferMemoryRequirements) \
   X(Memory, BindBufferMemory2) \
   X(Memory, MapMemory2) \
   X(Memory, UnmapMemory2) \
   X(Memory, GetBufferDeviceAddress) \
   X(Descriptor, CreateDescriptorUpdateTemplate) \
   X(Descriptor, DestroyDescriptorUpdateTemplate) \
   X(Descriptor, UpdateDescriptorSetWithTemplate) \
   X(Descriptor, GetDescriptorEXT) \
   X(Descriptor, WriteResourceDescriptorsEXT) \
   X(Descriptor, WriteSamplerDescriptorsEXT) \
   X(RenderPass, CreateRenderPass2) \
   X(RenderPass, CmdBeginRenderPass2) \
   X(RenderPass, CmdNextSubpass2) \
   X(RenderPass, CmdEndRenderPass2) \
   X(RenderPass, CmdBeginRendering) \
   X(RenderPass, CmdEndRendering) \
   X(RenderPass, CmdEndRendering2) \
   X(Queue, QueueSubmit2) \
   X(State, CmdBindDescriptorSets2) \
   X(State, CmdPushConstants2) \
   X(State, CmdPushDescriptorSet) \
   X(State, CmdPushDescriptorSet2) \
   X(State, CmdPushDescriptorSetWithTemplate) \
   X(State, CmdPushDescriptorSetWithTemplate2) \
   X(State, CmdBindDescriptorBuffersEXT) \
   X(State, CmdSetDescriptorBufferOffsetsEXT) \
   X(State, CmdSetDescriptorBufferOffsets2EXT) \
   X(State, CmdBindDescriptorBufferEmbeddedSamplersEXT) \
   X(State, CmdBindDescriptorBufferEmbeddedSamplers2EXT) \
   X(State, CmdBindResourceHeapEXT) \
   X(State, CmdBindSamplerHeapEXT) \
   X(State, CmdPushDataEXT) \
   X(State, CmdBeginQueryIndexedEXT) \
   X(State, CmdEndQueryIndexedEXT) \
   X(State, CmdBeginConditionalRenderingEXT) \
   X(State, CmdEndConditionalRenderingEXT) \
   X(State, CmdBeginTransformFeedbackEXT) \
   X(State, CmdEndTransformFeedbackEXT) \
   X(State, CmdSetRenderingAttachmentLocations) \
   X(State, CmdSetRenderingInputAttachmentIndices) \
   X(State, CmdSetViewportWithCount) \
   X(State, CmdSetScissorWithCount) \
   X(State, CmdSetCullMode) \
   X(State, CmdSetFrontFace) \
   X(State, CmdSetPrimitiveTopology) \
   X(State, CmdBindShadersEXT) \
   X(State, CmdSetDepthTestEnable) \
   X(State, CmdSetDepthWriteEnable) \
   X(State, CmdSetDepthCompareOp) \
   X(State, CmdSetDepthBiasEnable) \
   X(State, CmdSetStencilTestEnable) \
   X(State, CmdSetStencilOp) \
   X(State, CmdSetColorBlendEnableEXT) \
   X(State, CmdSetColorBlendEquationEXT) \
   X(State, CmdSetColorWriteMaskEXT) \
   X(State, CmdPipelineBarrier2) \
   X(State, CmdSetEvent2) \
   X(State, CmdWaitEvents2) \
   X(State, CmdBindVertexBuffers2) \
   X(State, CmdBindIndexBuffer2) \
   X(State, CmdSetRasterizerDiscardEnable) \
   X(State, CmdSetPrimitiveRestartEnable) \
   X(State, CmdSetDepthBoundsTestEnable) \
   X(State, CmdSetPatchControlPointsEXT) \
   X(State, CmdSetLogicOpEXT) \
   X(State, CmdSetVertexInputEXT) \
   X(State, CmdSetDepthBias2EXT) \
   X(State, CmdSetTessellationDomainOriginEXT) \
   X(State, CmdSetDepthClampEnableEXT) \
   X(State, CmdSetPolygonModeEXT) \
   X(State, CmdSetRasterizationSamplesEXT) \
   X(State, CmdSetSampleMaskEXT) \
   X(State, CmdSetAlphaToCoverageEnableEXT) \
   X(State, CmdSetAlphaToOneEnableEXT) \
   X(State, CmdSetLogicOpEnableEXT) \
   X(State, CmdSetRasterizationStreamEXT) \
   X(State, CmdSetDepthClipEnableEXT) \
   X(State, CmdSetSampleLocationsEnableEXT) \
   X(State, CmdSetSampleLocationsEXT) \
   X(State, CmdSetProvokingVertexModeEXT) \
   X(State, CmdSetLineRasterizationModeEXT) \
   X(State, CmdSetLineStippleEnableEXT) \
   X(State, CmdSetDepthClipNegativeOneToOneEXT) \
   X(Draw, CmdDrawIndirectCount) \
   X(Draw, CmdDrawIndexedIndirectCount) \
   X(Draw, CmdDrawMultiEXT) \
   X(Draw, CmdDrawMultiIndexedEXT) \
   X(Draw, CmdDrawIndirectByteCountEXT) \
   X(Draw, CmdDrawMeshTasksEXT) \
   X(Draw, CmdDrawMeshTasksIndirectEXT) \
   X(Draw, CmdDrawMeshTasksIndirectCountEXT) \
   X(Draw, CmdDrawMeshTasksNV) \
   X(Draw, CmdDrawMeshTasksIndirectNV) \
   X(Draw, CmdDrawMeshTasksIndirectCountNV) \
   X(Draw, CmdDrawIndirect2KHR) \
   X(Draw, CmdDrawIndexedIndirect2KHR) \
   X(Draw, CmdDrawIndirectCount2KHR) \
   X(Draw, CmdDrawIndexedIndirectCount2KHR) \
   X(Draw, CmdDrawMeshTasksIndirect2EXT) \
   X(Draw, CmdDrawMeshTasksIndirectCount2EXT) \
   X(State, CmdExecuteGeneratedCommandsEXT) \
   X(State, CmdExecuteGeneratedCommandsNV) \
   X(State, CmdPreprocessGeneratedCommandsEXT) \
   X(Dispatch, CmdDispatchIndirect2KHR) \
   X(Dispatch, CmdTraceRaysKHR) \
   X(Dispatch, CmdTraceRaysIndirectKHR) \
   X(Dispatch, CmdTraceRaysIndirect2KHR) \
   X(Dispatch, CmdDispatchBase) \
   X(Copy, CmdCopyImage2) \
   X(Copy, CmdBlitImage2) \
   X(Copy, CmdResolveImage2) \
   X(Copy, CmdCopyBuffer2) \
   X(Copy, CmdCopyBufferToImage2) \
   X(Copy, CmdCopyImageToBuffer2)

// What Luma's own work calls, besides the hooked ones
#define LUMA_VULKAN_OWN_FUNCTIONS(X) \
   X(GetBufferMemoryRequirements) \
   X(GetImageMemoryRequirements) \
   X(BindImageMemory) \
   X(ResetFences) \
   X(SetHdrMetadataEXT) \
   X(AcquireFullScreenExclusiveModeEXT) \
   X(ReleaseFullScreenExclusiveModeEXT) \
   X(GetDeviceFaultInfoEXT) \
   X(SetDebugUtilsObjectNameEXT) \
   X(CmdWriteBufferMarkerAMD) \
   X(GetDescriptorSetLayoutBindingOffsetEXT) \
   X(CreateFence) \
   X(DestroyFence) \
   X(GetFenceStatus) \
   X(WaitForFences) \
   X(CreateSemaphore) \
   X(DestroySemaphore) \
   X(CreateDescriptorPool) \
   X(CreateQueryPool) \
   X(DestroyQueryPool) \
   X(GetQueryPoolResults) \
   X(CmdResetQueryPool) \
   X(CmdWriteTimestamp) \
   X(WaitSemaphores) \
   X(GetSemaphoreCounterValue) \
   X(SignalSemaphore) \
   X(ImportSemaphoreWin32HandleKHR) \
   X(GetMemoryWin32HandlePropertiesKHR) \
   X(SetLatencySleepModeNV) \
   X(LatencySleepNV) \
   X(SetLatencyMarkerNV) \
   X(GetLatencyTimingsNV)

// The other commands of a command buffer but video's, for one that is split (Tracking::Vulkan::Splits): X(kind, name). A State one sets what
// can't be set again after a split. They are hooked only where the game's module asks for splits.
#define LUMA_VULKAN_SPLIT_FUNCTIONS(X) \
   X(Other, CmdBuildAccelerationStructureNV) \
   X(Other, CmdBuildAccelerationStructuresIndirectKHR) \
   X(Other, CmdBuildAccelerationStructuresKHR) \
   X(Other, CmdBuildMicromapsEXT) \
   X(Other, CmdCopyAccelerationStructureKHR) \
   X(Other, CmdCopyAccelerationStructureNV) \
   X(Other, CmdCopyAccelerationStructureToMemoryKHR) \
   X(Other, CmdCopyMemoryIndirectNV) \
   X(Other, CmdCopyMemoryToAccelerationStructureKHR) \
   X(Other, CmdCopyMemoryToImageIndirectNV) \
   X(Other, CmdCopyMemoryToMicromapEXT) \
   X(Other, CmdCopyMicromapEXT) \
   X(Other, CmdCopyMicromapToMemoryEXT) \
   X(Other, CmdCopyQueryPoolResults) \
   X(Other, CmdCuLaunchKernelNVX) \
   X(Other, CmdCudaLaunchKernelNV) \
   X(Other, CmdDebugMarkerBeginEXT) \
   X(Other, CmdDebugMarkerEndEXT) \
   X(Other, CmdDebugMarkerInsertEXT) \
   X(Other, CmdBeginDebugUtilsLabelEXT) \
   X(Other, CmdEndDebugUtilsLabelEXT) \
   X(Other, CmdInsertDebugUtilsLabelEXT) \
   X(Other, CmdDecompressMemoryNV) \
   X(Other, CmdDecompressMemoryIndirectCountNV) \
   X(Other, CmdDrawClusterHUAWEI) \
   X(Other, CmdDrawClusterIndirectHUAWEI) \
   X(Other, CmdOpticalFlowExecuteNV) \
   X(Other, CmdPreprocessGeneratedCommandsNV) \
   X(Other, CmdResetEvent) \
   X(Other, CmdResetEvent2) \
   X(Other, CmdResetQueryPool) \
   X(Other, CmdSetCheckpointNV) \
   X(Other, CmdSetDeviceMask) \
   X(Other, CmdSetEvent) \
   X(Other, CmdSubpassShadingHUAWEI) \
   X(Other, CmdTraceRaysNV) \
   X(Other, CmdUpdatePipelineIndirectBufferNV) \
   X(Other, CmdWriteAccelerationStructuresPropertiesKHR) \
   X(Other, CmdWriteAccelerationStructuresPropertiesNV) \
   X(Other, CmdWriteBufferMarkerAMD) \
   X(Other, CmdWriteBufferMarker2AMD) \
   X(Other, CmdWriteMicromapsPropertiesEXT) \
   X(Other, CmdWriteTimestamp) \
   X(Other, CmdWriteTimestamp2) \
   X(Other, CmdBindTransformFeedbackBuffersEXT) \
   X(State, CmdBindInvocationMaskHUAWEI) \
   X(State, CmdBindPipelineShaderGroupNV) \
   X(State, CmdBindShadingRateImageNV) \
   X(State, CmdSetAttachmentFeedbackLoopEnableEXT) \
   X(State, CmdSetCoarseSampleOrderNV) \
   X(State, CmdSetColorBlendAdvancedEXT) \
   X(State, CmdSetColorWriteEnableEXT) \
   X(State, CmdSetConservativeRasterizationModeEXT) \
   X(State, CmdSetCoverageModulationModeNV) \
   X(State, CmdSetCoverageModulationTableEnableNV) \
   X(State, CmdSetCoverageModulationTableNV) \
   X(State, CmdSetCoverageReductionModeNV) \
   X(State, CmdSetCoverageToColorEnableNV) \
   X(State, CmdSetCoverageToColorLocationNV) \
   X(State, CmdSetDepthClampRangeEXT) \
   X(State, CmdSetDiscardRectangleEXT) \
   X(State, CmdSetDiscardRectangleEnableEXT) \
   X(State, CmdSetDiscardRectangleModeEXT) \
   X(State, CmdSetExclusiveScissorEnableNV) \
   X(State, CmdSetExclusiveScissorNV) \
   X(State, CmdSetExtraPrimitiveOverestimationSizeEXT) \
   X(State, CmdSetFragmentShadingRateEnumNV) \
   X(State, CmdSetFragmentShadingRateKHR) \
   X(State, CmdSetLineStipple) \
   X(State, CmdSetPerformanceMarkerINTEL) \
   X(State, CmdSetPerformanceOverrideINTEL) \
   X(State, CmdSetPerformanceStreamMarkerINTEL) \
   X(State, CmdSetRayTracingPipelineStackSizeKHR) \
   X(State, CmdSetRepresentativeFragmentTestEnableNV) \
   X(State, CmdSetShadingRateImageEnableNV) \
   X(State, CmdSetViewportShadingRatePaletteNV) \
   X(State, CmdSetViewportSwizzleNV) \
   X(State, CmdSetViewportWScalingEnableNV) \
   X(State, CmdSetViewportWScalingNV)
// clang-format on

namespace Luma {
namespace Hooks {
namespace Vulkan {
// The next functions of the chain, by their extension's name where the device only has that one. Null for those it doesn't have.
struct DeviceFunctions
{
#define LUMA_DECLARE_HOOKED(group, name) PFN_vk##name name = nullptr;
#define LUMA_DECLARE_OWN(name) PFN_vk##name name = nullptr;
   LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_DECLARE_HOOKED)
   LUMA_VULKAN_OWN_FUNCTIONS(LUMA_DECLARE_OWN)
#undef LUMA_DECLARE_HOOKED
#undef LUMA_DECLARE_OWN
};

struct SplitFunctions
{
#define LUMA_DECLARE_SPLIT(kind, name) PFN_vk##name name = nullptr;
   LUMA_VULKAN_SPLIT_FUNCTIONS(LUMA_DECLARE_SPLIT)
#undef LUMA_DECLARE_SPLIT
};
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
