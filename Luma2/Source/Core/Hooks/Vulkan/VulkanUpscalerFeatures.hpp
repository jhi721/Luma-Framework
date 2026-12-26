#pragma once

#include <cstddef>
#include <cstdint>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
// What uses a feature: the upscaler SDKs, of which only those the module is built with count (LUMA_USE_*), and Reflex
enum UpscalerSdk : uint8_t
{
   SDK_NGX = 1 << 0,
   SDK_XESS = 1 << 1,
   SDK_FSR = 1 << 2,
   REFLEX = 1 << 3,
   SR_BRIDGE = 1 << 4, // The 64 bit helper of a 32 bit game, which has the SDKs
};

// VkPhysicalDeviceShaderFloat8FeaturesEXT, newer than the headers
struct ShaderFloat8Features
{
   static constexpr VkStructureType TYPE = VkStructureType(1000567000);
   static constexpr const char* EXTENSION = "VK_EXT_shader_float8";

   VkStructureType sType;
   void* pNext;
   VkBool32 shaderFloat8;
   VkBool32 shaderFloat8CooperativeMatrix;
};

// VkPhysicalDeviceFeatures2's own are in DeviceCreation
struct UpscalerFeatureInfo
{
   UpscalerFeature feature;
   const char* name;
   uint8_t sdks;
   const char* extension;
   // The extension's structure
   VkStructureType type;
   size_t offset;
   // Vulkan 1.1's, 1.2's or 1.3's one, for the features they took in: the two can't be in one chain
   VkStructureType core_type = VK_STRUCTURE_TYPE_MAX_ENUM;
   size_t core_offset = 0;
};

#define LUMA_FEATURE(feature, sdks, extension, structure, type, member) \
   {UpscalerFeature::feature, #member, sdks, extension, type, offsetof(structure, member)}
#define LUMA_CORE_FEATURE(feature, sdks, extension, structure, type, member, version)                                                                       \
   {UpscalerFeature::feature, #member, sdks, extension, type, offsetof(structure, member), VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_##version##_FEATURES, \
      offsetof(VkPhysicalDeviceVulkan1##version##Features, member)}

// NGX: what NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements returns.
// XeSS: its developer guide, "Initialization Vulkan specific". What its library asks for is checked when it's loaded.
// FSR: what AMD's backend (ffx_vk.cpp) and the device of its sample (device_vk.cpp) use, SDK 2.4.0. It has no query, and chooses its shaders by
// what the card has, not by what the device was made with: see FindMissingFeature.
// Reflex: what VK_NV_low_latency2 depends on
// Without any: only for frame generation, whose provider says what it needs (DeviceAdditions)
constexpr UpscalerFeatureInfo UPSCALER_FEATURES[] = {
   LUMA_CORE_FEATURE(BufferDeviceAddress, SDK_NGX, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, VkPhysicalDeviceBufferDeviceAddressFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, bufferDeviceAddress, 2),
   LUMA_FEATURE(MutableDescriptorType, SDK_XESS, VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME, VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT, mutableDescriptorType),
   LUMA_CORE_FEATURE(Int8, SDK_XESS | SDK_FSR, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME, VkPhysicalDeviceShaderFloat16Int8Features,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, shaderInt8, 2),
   LUMA_CORE_FEATURE(Float16, SDK_XESS | SDK_FSR, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME, VkPhysicalDeviceShaderFloat16Int8Features,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, shaderFloat16, 2),
   LUMA_CORE_FEATURE(IntegerDotProduct, SDK_XESS | SDK_FSR, VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME, VkPhysicalDeviceShaderIntegerDotProductFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES, shaderIntegerDotProduct, 3),
   LUMA_CORE_FEATURE(ScalarBlockLayout, SDK_XESS | SDK_FSR, VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME, VkPhysicalDeviceScalarBlockLayoutFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES, scalarBlockLayout, 2),
   LUMA_CORE_FEATURE(Storage16, SDK_FSR, VK_KHR_16BIT_STORAGE_EXTENSION_NAME, VkPhysicalDevice16BitStorageFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, storageBuffer16BitAccess, 1),
   LUMA_CORE_FEATURE(Storage8, SDK_FSR, VK_KHR_8BIT_STORAGE_EXTENSION_NAME, VkPhysicalDevice8BitStorageFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES, storageBuffer8BitAccess, 2),
   LUMA_CORE_FEATURE(SubgroupExtendedTypes, SDK_FSR, VK_KHR_SHADER_SUBGROUP_EXTENDED_TYPES_EXTENSION_NAME, VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES, shaderSubgroupExtendedTypes, 2),
   LUMA_CORE_FEATURE(MemoryModel, SDK_FSR, VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME, VkPhysicalDeviceVulkanMemoryModelFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES, vulkanMemoryModel, 2),
   LUMA_CORE_FEATURE(MemoryModelDeviceScope, SDK_FSR, VK_KHR_VULKAN_MEMORY_MODEL_EXTENSION_NAME, VkPhysicalDeviceVulkanMemoryModelFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES, vulkanMemoryModelDeviceScope, 2),
   LUMA_CORE_FEATURE(PartiallyBound, SDK_FSR, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, VkPhysicalDeviceDescriptorIndexingFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES, descriptorBindingPartiallyBound, 2),
   LUMA_CORE_FEATURE(StorageBufferNonUniformIndexing, SDK_FSR, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, VkPhysicalDeviceDescriptorIndexingFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES, shaderStorageBufferArrayNonUniformIndexing, 2),
   LUMA_CORE_FEATURE(SeparateDepthStencilLayouts, SDK_FSR, VK_KHR_SEPARATE_DEPTH_STENCIL_LAYOUTS_EXTENSION_NAME, VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES, separateDepthStencilLayouts, 2),
   LUMA_CORE_FEATURE(SubgroupSizeControl, SDK_FSR, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME, VkPhysicalDeviceSubgroupSizeControlFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES, subgroupSizeControl, 3),
   LUMA_CORE_FEATURE(FullSubgroups, SDK_FSR, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME, VkPhysicalDeviceSubgroupSizeControlFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES, computeFullSubgroups, 3),
   LUMA_CORE_FEATURE(DemoteToHelperInvocation, SDK_FSR, VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME,
      VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES,
      shaderDemoteToHelperInvocation, 3),
   LUMA_CORE_FEATURE(Maintenance4, SDK_FSR, VK_KHR_MAINTENANCE_4_EXTENSION_NAME, VkPhysicalDeviceMaintenance4Features,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES, maintenance4, 3),
   LUMA_FEATURE(DerivativeGroupLinear, SDK_FSR, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME, VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR, computeDerivativeGroupLinear),
   LUMA_FEATURE(CooperativeMatrix, SDK_FSR, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, VkPhysicalDeviceCooperativeMatrixFeaturesKHR,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR, cooperativeMatrix),
   LUMA_FEATURE(Float8, SDK_FSR, ShaderFloat8Features::EXTENSION, ShaderFloat8Features, ShaderFloat8Features::TYPE, shaderFloat8),
   LUMA_FEATURE(Float8CooperativeMatrix, SDK_FSR, ShaderFloat8Features::EXTENSION, ShaderFloat8Features, ShaderFloat8Features::TYPE, shaderFloat8CooperativeMatrix),
   LUMA_CORE_FEATURE(TimelineSemaphore, REFLEX | SR_BRIDGE, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VkPhysicalDeviceTimelineSemaphoreFeatures,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, timelineSemaphore, 2),
   LUMA_FEATURE(PresentId, REFLEX, VK_KHR_PRESENT_ID_EXTENSION_NAME, VkPhysicalDevicePresentIdFeaturesKHR,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, presentId),
   LUMA_CORE_FEATURE(Synchronization2, 0, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VkPhysicalDeviceSynchronization2Features,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, synchronization2, 3),
   LUMA_CORE_FEATURE(PrivateData, 0, VK_EXT_PRIVATE_DATA_EXTENSION_NAME, VkPhysicalDevicePrivateDataFeatures, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES,
      privateData, 3),
   // Only Vulkan 1.2's structure has the boolean that stands for the extension
   {UpscalerFeature::DescriptorIndexing, "descriptorIndexing", 0, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
      offsetof(VkPhysicalDeviceDescriptorIndexingFeatures, runtimeDescriptorArray), VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
      offsetof(VkPhysicalDeviceVulkan12Features, descriptorIndexing)},
};

#undef LUMA_FEATURE
#undef LUMA_CORE_FEATURE

// Of a features structure: they only have booleans after the header
inline const VkBool32& GetFeature(const void* structure, size_t offset)
{
   return *reinterpret_cast<const VkBool32*>(static_cast<const std::byte*>(structure) + offset);
}

inline VkBool32& GetFeature(void* structure, size_t offset)
{
   return *reinterpret_cast<VkBool32*>(static_cast<std::byte*>(structure) + offset);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
