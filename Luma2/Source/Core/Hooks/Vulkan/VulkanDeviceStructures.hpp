#pragma once

#include <cstddef>
#include <cstdint>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

#include <vulkan/vk_layer.h>

namespace Luma {
namespace Hooks {
namespace Vulkan {
// The features structures newer than the headers, from the registry (1.4.372), without those of mobile GPUs. They only have booleans. DXVK
// chains some of them ahead of what Luma has to change.
struct NewFeatures
{
   int32_t type;
   uint32_t booleans;
};

constexpr NewFeatures NEW_FEATURES[] = {
   {55, 21}, // Vulkan14
   {1000133000, 4}, // GpaAMD
   {1000135009, 2}, // DescriptorHeapEXT
   {1000141000, 3}, // ShaderBfloat16KHR
   {1000208000, 3}, // PresentTimingEXT
   {1000231000, 1}, // ShaderConstantDataKHR
   {1000233000, 1}, // ShaderAbortKHR
   {1000288000, 1}, // TextureCompressionASTC3DEXT
   {1000305000, 1}, // ShaderSplitBarrierEXT
   {1000318006, 1}, // DeviceAddressCommandsKHR
   {1000361000, 1}, // PresentModeFifoLatestReadyKHR
   {1000387000, 1}, // ShaderUntypedPointersKHR
   {1000390000, 1}, // VideoEncodeRgbConversionVALVE
   {1000429008, 2}, // RayTracingLinearSweptSpheresNV
   {1000432000, 1}, // ApplicationDriverStateNV
   {1000479002, 1}, // PresentId2KHR
   {1000480001, 1}, // PresentWait2KHR
   {1000491000, 2}, // CooperativeVectorNV
   {1000504000, 1}, // InternallySynchronizedQueuesKHR
   {1000513004, 1}, // VideoEncodeAV1KHR
   {1000514000, 1}, // VideoDecodeVP9KHR
   {1000527000, 2}, // UnifiedImageLayoutsKHR
   {1000549000, 2}, // CopyMemoryIndirectKHR
   {1000552004, 1}, // VideoEncodeIntraRefreshKHR
   {1000553009, 1}, // VideoEncodeQuantizationMapKHR
   {1000567000, 2}, // ShaderFloat8EXT
   {1000569000, 1}, // ClusterAccelerationStructureNV
   {1000570000, 1}, // PartitionedAccelerationStructureNV
   {1000573000, 4}, // FaultKHR
   {1000574000, 1}, // Maintenance8KHR
   {1000579000, 3}, // ShaderFmaKHR
   {1000580001, 1}, // PushConstantBankNV
   {1000581000, 1}, // RayTracingInvocationReorderEXT
   {1000584000, 1}, // Maintenance9KHR
   {1000586000, 1}, // VideoMaintenance2KHR
   {1000593000, 7}, // CooperativeMatrix2NV
   {1000598000, 1}, // VideoEncodeFeedback2KHR
   {1000608000, 1}, // VertexAttributeRobustnessEXT
   {1000611000, 1}, // FragmentDensityMapLayeredVALVE
   {1000613001, 1}, // PresentMeteringNV
   {1000616000, 1}, // MultisampledRenderToSwapchainEXT
   {1000620000, 1}, // ZeroInitializeDeviceMemoryEXT
   {1000623000, 1}, // OpacityMicromapKHR
   {1000627000, 1}, // Shader64BitIndexingEXT
   {1000628000, 1}, // CustomResolveEXT
   {1000630000, 1}, // Maintenance10KHR
   {1000635000, 1}, // ShaderLongVectorEXT
   {1000642000, 1}, // ShaderUniformBufferUnsizedArrayEXT
   {1000645001, 1}, // ComputeOccupancyPriorityNV
   {1000657000, 1}, // Maintenance11KHR
   {1000659000, 5}, // CooperativeMatrixMaintenance1EXT
   {1000662000, 1}, // ShaderSubgroupPartitionedEXT
   {1000668004, 1}, // ExtendedFlagsKHR
   {1000672000, 4}, // ShaderOCPMicroscalingTypesEXT
   {1000673000, 4}, // ShaderMixedFloatDotProductVALVE
   {1000677000, 1}, // ExternalSemaphoreDrmSyncobjEXT
   {1000678000, 1}, // PrimitiveRestartIndexEXT
   {1000679000, 1}, // VertexAddressBindingUnrestrictedEXT
   {1000680000, 1}, // Maintenance12KHR
   {1000687000, 1}, // ImageTilingControlEXT
   {1000689000, 1}, // CooperativeMatrixDecodeVectorNV
   {1000699000, 3}, // CooperativeVectorEXT
   {1000705000, 1}, // ShaderEarlyAndLateFragmentTestsEXT
   {1000707000, 1}, // PrivateDataBaseHandleNV
   {1000709000, 1}, // BufferDeviceAddressAllocationAlignmentVALVE
   {1000714000, 1}, // YcbcrImageMipmapsNV
   {1000715000, 1}, // VideoEncodeDownsampledPicturesNV
   {1000717000, 1}, // VideoEncodeRateLimitedQuantizationMapNV
};

struct DeviceStructure
{
   size_t size = 0;
   size_t end = 0; // Of a features structure's booleans: an odd number of them has four bytes after it that nobody sets
};

struct AnyMember
{
   template <typename T>
   operator T() const;
};

template <typename T, typename... Members>
constexpr size_t CountMembers()
{
   if constexpr (requires { T{Members{}..., AnyMember{}}; })
      return CountMembers<T, Members..., AnyMember>();
   else
      return sizeof...(Members);
}

// sType, pNext and the booleans
template <typename T>
constexpr DeviceStructure STRUCTURE = {sizeof(T), sizeof(VkBaseInStructure) + (CountMembers<T>() - 2) * sizeof(VkBool32)};
template <>
constexpr DeviceStructure STRUCTURE<VkPhysicalDeviceFeatures2> = {sizeof(VkPhysicalDeviceFeatures2), offsetof(VkPhysicalDeviceFeatures2, features) + sizeof(VkPhysicalDeviceFeatures)};

// Of the structures that can be in a VkDeviceCreateInfo's chain, zeros for those Luma doesn't know: every features structure of vulkan_core.h and
// the newer ones above, the others that extend it and the loader's
constexpr DeviceStructure GetDeviceStructure(VkStructureType type)
{
   switch (type)
   {
   case VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO: return STRUCTURE<VkLayerDeviceCreateInfo>;
   case VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO: return STRUCTURE<VkDeviceGroupDeviceCreateInfo>;
   case VK_STRUCTURE_TYPE_DEVICE_PRIVATE_DATA_CREATE_INFO: return STRUCTURE<VkDevicePrivateDataCreateInfo>;
   case VK_STRUCTURE_TYPE_DEVICE_DIAGNOSTICS_CONFIG_CREATE_INFO_NV: return STRUCTURE<VkDeviceDiagnosticsConfigCreateInfoNV>;
   case VK_STRUCTURE_TYPE_DEVICE_MEMORY_OVERALLOCATION_CREATE_INFO_AMD: return STRUCTURE<VkDeviceMemoryOverallocationCreateInfoAMD>;
   case VK_STRUCTURE_TYPE_DEVICE_DEVICE_MEMORY_REPORT_CREATE_INFO_EXT: return STRUCTURE<VkDeviceDeviceMemoryReportCreateInfoEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES: return STRUCTURE<VkPhysicalDevice16BitStorageFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT: return STRUCTURE<VkPhysicalDevice4444FormatsFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES: return STRUCTURE<VkPhysicalDevice8BitStorageFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceAccelerationStructureFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceAddressBindingReportFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_AMIGO_PROFILING_FEATURES_SEC: return STRUCTURE<VkPhysicalDeviceAmigoProfilingFeaturesSEC>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD: return STRUCTURE<VkPhysicalDeviceAntiLagFeaturesAMD>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ASTC_DECODE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceASTCDecodeFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BLEND_OPERATION_ADVANCED_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceBlendOperationAdvancedFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceBorderColorSwizzleFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES: return STRUCTURE<VkPhysicalDeviceBufferDeviceAddressFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceBufferDeviceAddressFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CLUSTER_CULLING_SHADER_FEATURES_HUAWEI: return STRUCTURE<VkPhysicalDeviceClusterCullingShaderFeaturesHUAWEI>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CLUSTER_CULLING_SHADER_VRS_FEATURES_HUAWEI: return STRUCTURE<VkPhysicalDeviceClusterCullingShaderVrsFeaturesHUAWEI>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COHERENT_MEMORY_FEATURES_AMD: return STRUCTURE<VkPhysicalDeviceCoherentMemoryFeaturesAMD>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COLOR_WRITE_ENABLE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceColorWriteEnableFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMMAND_BUFFER_INHERITANCE_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceCommandBufferInheritanceFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceConditionalRenderingFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceCooperativeMatrixFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceCooperativeMatrixFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COPY_MEMORY_INDIRECT_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceCopyMemoryIndirectFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CORNER_SAMPLED_IMAGE_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceCornerSampledImageFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COVERAGE_REDUCTION_MODE_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceCoverageReductionModeFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUBIC_CLAMP_FEATURES_QCOM: return STRUCTURE<VkPhysicalDeviceCubicClampFeaturesQCOM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUBIC_WEIGHTS_FEATURES_QCOM: return STRUCTURE<VkPhysicalDeviceCubicWeightsFeaturesQCOM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUDA_KERNEL_LAUNCH_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceCudaKernelLaunchFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceCustomBorderColorFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEDICATED_ALLOCATION_IMAGE_ALIASING_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceDedicatedAllocationImageAliasingFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceDepthBiasControlFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLAMP_CONTROL_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceDepthClampControlFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLAMP_ZERO_ONE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceDepthClampZeroOneFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceDepthClipControlFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceDepthClipEnableFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceDescriptorBufferFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES: return STRUCTURE<VkPhysicalDeviceDescriptorIndexingFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_POOL_OVERALLOCATION_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceDescriptorPoolOverallocationFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_SET_HOST_MAPPING_FEATURES_VALVE: return STRUCTURE<VkPhysicalDeviceDescriptorSetHostMappingFeaturesVALVE>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_COMPUTE_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceDeviceGeneratedCommandsComputeFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceDeviceGeneratedCommandsFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_MEMORY_REPORT_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceDeviceMemoryReportFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DIAGNOSTICS_CONFIG_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceDiagnosticsConfigFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES: return STRUCTURE<VkPhysicalDeviceDynamicRenderingFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXCLUSIVE_SCISSOR_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceExclusiveScissorFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceExtendedDynamicState2FeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceExtendedDynamicState3FeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceExtendedDynamicStateFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_SPARSE_ADDRESS_SPACE_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceExtendedSparseAddressSpaceFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_RDMA_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceExternalMemoryRDMAFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceFaultFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: return STRUCTURE<VkPhysicalDeviceFeatures2>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_2_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceFragmentDensityMap2FeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceFragmentDensityMapFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_OFFSET_FEATURES_QCOM: return STRUCTURE<VkPhysicalDeviceFragmentDensityMapOffsetFeaturesQCOM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_ENUMS_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceFragmentShadingRateEnumsFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceFragmentShadingRateFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAME_BOUNDARY_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceFrameBoundaryFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GLOBAL_PRIORITY_QUERY_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceGlobalPriorityQueryFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceHostImageCopyFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES: return STRUCTURE<VkPhysicalDeviceHostQueryResetFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES: return STRUCTURE<VkPhysicalDeviceImagelessFramebufferFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_2D_VIEW_OF_3D_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceImage2DViewOf3DFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ALIGNMENT_CONTROL_FEATURES_MESA: return STRUCTURE<VkPhysicalDeviceImageAlignmentControlFeaturesMESA>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceImageCompressionControlFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_COMPRESSION_CONTROL_SWAPCHAIN_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceImageCompressionControlSwapchainFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_2_FEATURES_QCOM: return STRUCTURE<VkPhysicalDeviceImageProcessing2FeaturesQCOM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_PROCESSING_FEATURES_QCOM: return STRUCTURE<VkPhysicalDeviceImageProcessingFeaturesQCOM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES: return STRUCTURE<VkPhysicalDeviceImageRobustnessFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_SLICED_VIEW_OF_3D_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceImageSlicedViewOf3DFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_VIEW_MIN_LOD_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceImageViewMinLodFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceIndexTypeUint8FeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INHERITED_VIEWPORT_SCISSOR_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceInheritedViewportScissorFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES: return STRUCTURE<VkPhysicalDeviceInlineUniformBlockFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INVOCATION_MASK_FEATURES_HUAWEI: return STRUCTURE<VkPhysicalDeviceInvocationMaskFeaturesHUAWEI>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LEGACY_DITHERING_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceLegacyDitheringFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LEGACY_VERTEX_ATTRIBUTES_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceLegacyVertexAttributesFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINEAR_COLOR_ATTACHMENT_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceLinearColorAttachmentFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceLineRasterizationFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES: return STRUCTURE<VkPhysicalDeviceMaintenance4Features>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceMaintenance5FeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceMaintenance6FeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_7_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceMaintenance7FeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceMapMemoryPlacedFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_DECOMPRESSION_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceMemoryDecompressionFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceMemoryPriorityFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceMeshShaderFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceMeshShaderFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceMultisampledRenderToSingleSampledFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES: return STRUCTURE<VkPhysicalDeviceMultiviewFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PER_VIEW_RENDER_AREAS_FEATURES_QCOM: return STRUCTURE<VkPhysicalDeviceMultiviewPerViewRenderAreasFeaturesQCOM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PER_VIEW_VIEWPORTS_FEATURES_QCOM: return STRUCTURE<VkPhysicalDeviceMultiviewPerViewViewportsFeaturesQCOM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceMultiDrawFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NESTED_COMMAND_BUFFER_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceNestedCommandBufferFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceOpacityMicromapFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceOpticalFlowFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT: return STRUCTURE<VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PERFORMANCE_QUERY_FEATURES_KHR: return STRUCTURE<VkPhysicalDevicePerformanceQueryFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PER_STAGE_DESCRIPTOR_SET_FEATURES_NV: return STRUCTURE<VkPhysicalDevicePerStageDescriptorSetFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR: return STRUCTURE<VkPhysicalDevicePipelineBinaryFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES: return STRUCTURE<VkPhysicalDevicePipelineCreationCacheControlFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR: return STRUCTURE<VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_LIBRARY_GROUP_HANDLES_FEATURES_EXT: return STRUCTURE<VkPhysicalDevicePipelineLibraryGroupHandlesFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_PROPERTIES_FEATURES_EXT: return STRUCTURE<VkPhysicalDevicePipelinePropertiesFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_PROTECTED_ACCESS_FEATURES_EXT: return STRUCTURE<VkPhysicalDevicePipelineProtectedAccessFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT: return STRUCTURE<VkPhysicalDevicePipelineRobustnessFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_BARRIER_FEATURES_NV: return STRUCTURE<VkPhysicalDevicePresentBarrierFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR: return STRUCTURE<VkPhysicalDevicePresentIdFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR: return STRUCTURE<VkPhysicalDevicePresentWaitFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVES_GENERATED_QUERY_FEATURES_EXT: return STRUCTURE<VkPhysicalDevicePrimitivesGeneratedQueryFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT: return STRUCTURE<VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES: return STRUCTURE<VkPhysicalDevicePrivateDataFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES: return STRUCTURE<VkPhysicalDeviceProtectedMemoryFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceProvokingVertexFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAW_ACCESS_CHAINS_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceRawAccessChainsFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceRayQueryFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_INVOCATION_REORDER_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceRayTracingInvocationReorderFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MOTION_BLUR_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceRayTracingMotionBlurFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceRayTracingPipelineFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_VALIDATION_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceRayTracingValidationFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RELAXED_LINE_RASTERIZATION_FEATURES_IMG: return STRUCTURE<VkPhysicalDeviceRelaxedLineRasterizationFeaturesIMG>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RENDER_PASS_STRIPED_FEATURES_ARM: return STRUCTURE<VkPhysicalDeviceRenderPassStripedFeaturesARM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_REPRESENTATIVE_FRAGMENT_TEST_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceRepresentativeFragmentTestFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RGBA10X6_FORMATS_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceRGBA10X6FormatsFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceRobustness2FeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES: return STRUCTURE<VkPhysicalDeviceSamplerYcbcrConversionFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES: return STRUCTURE<VkPhysicalDeviceScalarBlockLayoutFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCHEDULING_CONTROLS_FEATURES_ARM: return STRUCTURE<VkPhysicalDeviceSchedulingControlsFeaturesARM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES: return STRUCTURE<VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT16_VECTOR_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceShaderAtomicFloat16VectorFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_2_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceShaderAtomicFloatFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES: return STRUCTURE<VkPhysicalDeviceShaderAtomicInt64Features>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CLOCK_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceShaderClockFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_BUILTINS_FEATURES_ARM: return STRUCTURE<VkPhysicalDeviceShaderCoreBuiltinsFeaturesARM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES: return STRUCTURE<VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES: return STRUCTURE<VkPhysicalDeviceShaderDrawParametersFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_EARLY_AND_LATE_FRAGMENT_TESTS_FEATURES_AMD: return STRUCTURE<VkPhysicalDeviceShaderEarlyAndLateFragmentTestsFeaturesAMD>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_EXPECT_ASSUME_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceShaderExpectAssumeFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: return STRUCTURE<VkPhysicalDeviceShaderFloat16Int8Features>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT_CONTROLS_2_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceShaderFloatControls2FeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_FOOTPRINT_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceShaderImageFootprintFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES: return STRUCTURE<VkPhysicalDeviceShaderIntegerDotProductFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_FUNCTIONS_2_FEATURES_INTEL: return STRUCTURE<VkPhysicalDeviceShaderIntegerFunctions2FeaturesINTEL>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceShaderObjectFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceShaderQuadControlFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_RELAXED_EXTENDED_INSTRUCTION_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceShaderRelaxedExtendedInstructionFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceShaderSMBuiltinsFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES: return STRUCTURE<VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES: return STRUCTURE<VkPhysicalDeviceShaderTerminateInvocationFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TILE_IMAGE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceShaderTileImageFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADING_RATE_IMAGE_FEATURES_NV: return STRUCTURE<VkPhysicalDeviceShadingRateImageFeaturesNV>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES: return STRUCTURE<VkPhysicalDeviceSubgroupSizeControlFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBPASS_MERGE_FEEDBACK_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceSubpassMergeFeedbackFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBPASS_SHADING_FEATURES_HUAWEI: return STRUCTURE<VkPhysicalDeviceSubpassShadingFeaturesHUAWEI>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES: return STRUCTURE<VkPhysicalDeviceSynchronization2Features>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceTexelBufferAlignmentFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES: return STRUCTURE<VkPhysicalDeviceTextureCompressionASTCHDRFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TILE_PROPERTIES_FEATURES_QCOM: return STRUCTURE<VkPhysicalDeviceTilePropertiesFeaturesQCOM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES: return STRUCTURE<VkPhysicalDeviceTimelineSemaphoreFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceTransformFeedbackFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES: return STRUCTURE<VkPhysicalDeviceUniformBufferStandardLayoutFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES: return STRUCTURE<VkPhysicalDeviceVariablePointersFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_MAINTENANCE_1_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceVideoMaintenance1FeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES: return STRUCTURE<VkPhysicalDeviceVulkan11Features>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: return STRUCTURE<VkPhysicalDeviceVulkan12Features>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: return STRUCTURE<VkPhysicalDeviceVulkan13Features>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES: return STRUCTURE<VkPhysicalDeviceVulkanMemoryModelFeatures>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR: return STRUCTURE<VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_YCBCR_2_PLANE_444_FORMATS_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceYcbcr2Plane444FormatsFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_YCBCR_DEGAMMA_FEATURES_QCOM: return STRUCTURE<VkPhysicalDeviceYcbcrDegammaFeaturesQCOM>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_YCBCR_IMAGE_ARRAYS_FEATURES_EXT: return STRUCTURE<VkPhysicalDeviceYcbcrImageArraysFeaturesEXT>;
   case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES: return STRUCTURE<VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeatures>;
   default: break;
   }
   for (const NewFeatures& features : NEW_FEATURES)
   {
      const size_t end = sizeof(VkBaseInStructure) + features.booleans * sizeof(VkBool32);
      if (features.type == int32_t(type))
         return {(end + alignof(VkBaseInStructure) - 1) / alignof(VkBaseInStructure) * alignof(VkBaseInStructure), end};
   }
   return {};
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
