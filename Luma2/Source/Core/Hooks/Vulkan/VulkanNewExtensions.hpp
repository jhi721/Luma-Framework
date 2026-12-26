#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

// What the hooks need of the extensions newer than the headers, with the registry's (1.4.370) names, values and layouts

#ifndef VK_KHR_maintenance10
constexpr VkStructureType VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_FLAGS_INFO_KHR = VkStructureType(1000630002);

struct VkRenderingAttachmentFlagsInfoKHR
{
   VkStructureType sType;
   const void* pNext;
   VkFlags flags;
};

struct VkRenderingEndInfoKHR
{
   VkStructureType sType;
   const void* pNext;
};

using PFN_vkCmdEndRendering2KHR = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkRenderingEndInfoKHR* info);
#endif

#ifndef VK_KHR_device_address_commands
struct VkDeviceAddressRangeKHR
{
   VkDeviceAddress address;
   VkDeviceSize size;
};

// Only passed on
struct VkDrawIndirect2InfoKHR;
struct VkDrawIndirectCount2InfoKHR;
struct VkDispatchIndirect2InfoKHR;

using PFN_vkCmdDrawIndirect2KHR = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info);
using PFN_vkCmdDrawIndexedIndirect2KHR = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info);
using PFN_vkCmdDrawIndirectCount2KHR = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info);
using PFN_vkCmdDrawIndexedIndirectCount2KHR = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info);
using PFN_vkCmdDrawMeshTasksIndirect2EXT = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info);
using PFN_vkCmdDrawMeshTasksIndirectCount2EXT = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info);
using PFN_vkCmdDispatchIndirect2KHR = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkDispatchIndirect2InfoKHR* info);
#endif

#ifndef VK_EXT_descriptor_heap
constexpr VkStructureType VK_STRUCTURE_TYPE_IMAGE_DESCRIPTOR_INFO_EXT = VkStructureType(1000135001);
constexpr VkStructureType VK_STRUCTURE_TYPE_RESOURCE_DESCRIPTOR_INFO_EXT = VkStructureType(1000135002);
constexpr VkStructureType VK_STRUCTURE_TYPE_BIND_HEAP_INFO_EXT = VkStructureType(1000135003);
constexpr VkStructureType VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT = VkStructureType(1000135004);
constexpr VkStructureType VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT = VkStructureType(1000135005);
constexpr VkStructureType VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT = VkStructureType(1000135006);
constexpr VkStructureType VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT = VkStructureType(1000135008);
constexpr VkStructureType VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_DESCRIPTOR_HEAP_INFO_EXT = VkStructureType(1000135010);
constexpr VkPipelineCreateFlags2KHR VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT = 0x1000000000ull;
constexpr VkBufferUsageFlagBits VK_BUFFER_USAGE_DESCRIPTOR_HEAP_BIT_EXT = VkBufferUsageFlagBits(0x10000000);
constexpr const char* VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME = "VK_EXT_descriptor_heap";

enum VkDescriptorMappingSourceEXT
{
   VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT = 0,
   VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT = 1,
   VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_EXT = 2,
   VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT = 3,
   VK_DESCRIPTOR_MAPPING_SOURCE_RESOURCE_HEAP_DATA_EXT = 4,
   VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_DATA_EXT = 5,
   VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT = 6,
   VK_DESCRIPTOR_MAPPING_SOURCE_INDIRECT_ADDRESS_EXT = 7,
   VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_SHADER_RECORD_INDEX_EXT = 8,
   VK_DESCRIPTOR_MAPPING_SOURCE_SHADER_RECORD_DATA_EXT = 9,
   VK_DESCRIPTOR_MAPPING_SOURCE_SHADER_RECORD_ADDRESS_EXT = 10,
};

enum VkSpirvResourceTypeFlagBitsEXT
{
   VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT = 0x00000001,
   VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT = 0x00000002,
   VK_SPIRV_RESOURCE_TYPE_READ_ONLY_IMAGE_BIT_EXT = 0x00000004,
   VK_SPIRV_RESOURCE_TYPE_READ_WRITE_IMAGE_BIT_EXT = 0x00000008,
   VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT = 0x00000010,
   VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT = 0x00000020,
   VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT = 0x00000040,
   VK_SPIRV_RESOURCE_TYPE_READ_WRITE_STORAGE_BUFFER_BIT_EXT = 0x00000080,
};

using VkSpirvResourceTypeFlagsEXT = VkFlags;

struct VkHostAddressRangeEXT
{
   void* address;
   size_t size;
};

struct VkHostAddressRangeConstEXT
{
   const void* address;
   size_t size;
};

struct VkTexelBufferDescriptorInfoEXT
{
   VkStructureType sType;
   const void* pNext;
   VkFormat format;
   VkDeviceAddressRangeKHR addressRange;
};

struct VkImageDescriptorInfoEXT
{
   VkStructureType sType;
   const void* pNext;
   const VkImageViewCreateInfo* pView;
   VkImageLayout layout;
};

union VkResourceDescriptorDataEXT
{
   const VkImageDescriptorInfoEXT* pImage;
   const VkTexelBufferDescriptorInfoEXT* pTexelBuffer;
   const VkDeviceAddressRangeKHR* pAddressRange;
   const void* pTensorARM;
};

struct VkResourceDescriptorInfoEXT
{
   VkStructureType sType;
   const void* pNext;
   VkDescriptorType type;
   VkResourceDescriptorDataEXT data;
};

struct VkBindHeapInfoEXT
{
   VkStructureType sType;
   const void* pNext;
   VkDeviceAddressRangeKHR heapRange;
   VkDeviceSize reservedRangeOffset;
   VkDeviceSize reservedRangeSize;
};

struct VkPhysicalDeviceDescriptorHeapPropertiesEXT
{
   VkStructureType sType;
   void* pNext;
   VkDeviceSize samplerHeapAlignment;
   VkDeviceSize resourceHeapAlignment;
   VkDeviceSize maxSamplerHeapSize;
   VkDeviceSize maxResourceHeapSize;
   VkDeviceSize minSamplerHeapReservedRange;
   VkDeviceSize minSamplerHeapReservedRangeWithEmbedded;
   VkDeviceSize minResourceHeapReservedRange;
   VkDeviceSize samplerDescriptorSize;
   VkDeviceSize imageDescriptorSize;
   VkDeviceSize bufferDescriptorSize;
   VkDeviceSize samplerDescriptorAlignment;
   VkDeviceSize imageDescriptorAlignment;
   VkDeviceSize bufferDescriptorAlignment;
   VkDeviceSize maxPushDataSize;
   size_t imageCaptureReplayOpaqueDataSize;
   uint32_t maxDescriptorHeapEmbeddedSamplers;
   uint32_t samplerYcbcrConversionCount;
   VkBool32 sparseDescriptorHeaps;
   VkBool32 protectedDescriptorHeaps;
};

struct VkPushDataInfoEXT
{
   VkStructureType sType;
   const void* pNext;
   uint32_t offset;
   VkHostAddressRangeConstEXT data;
};

struct VkCommandBufferInheritanceDescriptorHeapInfoEXT
{
   VkStructureType sType;
   const void* pNext;
   const VkBindHeapInfoEXT* pSamplerHeapBindInfo;
   const VkBindHeapInfoEXT* pResourceHeapBindInfo;
};

struct VkDescriptorMappingSourceConstantOffsetEXT
{
   uint32_t heapOffset;
   uint32_t heapArrayStride;
   const VkSamplerCreateInfo* pEmbeddedSampler;
   uint32_t samplerHeapOffset;
   uint32_t samplerHeapArrayStride;
};

struct VkDescriptorMappingSourcePushIndexEXT
{
   uint32_t heapOffset;
   uint32_t pushOffset;
   uint32_t heapIndexStride;
   uint32_t heapArrayStride;
   const VkSamplerCreateInfo* pEmbeddedSampler;
   VkBool32 useCombinedImageSamplerIndex;
   uint32_t samplerHeapOffset;
   uint32_t samplerPushOffset;
   uint32_t samplerHeapIndexStride;
   uint32_t samplerHeapArrayStride;
};

struct VkDescriptorMappingSourceIndirectIndexEXT
{
   uint32_t heapOffset;
   uint32_t pushOffset;
   uint32_t addressOffset;
   uint32_t heapIndexStride;
   uint32_t heapArrayStride;
   const VkSamplerCreateInfo* pEmbeddedSampler;
   VkBool32 useCombinedImageSamplerIndex;
   uint32_t samplerHeapOffset;
   uint32_t samplerPushOffset;
   uint32_t samplerAddressOffset;
   uint32_t samplerHeapIndexStride;
   uint32_t samplerHeapArrayStride;
};

struct VkDescriptorMappingSourceIndirectIndexArrayEXT
{
   uint32_t heapOffset;
   uint32_t pushOffset;
   uint32_t addressOffset;
   uint32_t heapIndexStride;
   const VkSamplerCreateInfo* pEmbeddedSampler;
   VkBool32 useCombinedImageSamplerIndex;
   uint32_t samplerHeapOffset;
   uint32_t samplerPushOffset;
   uint32_t samplerAddressOffset;
   uint32_t samplerHeapIndexStride;
};

struct VkDescriptorMappingSourceHeapDataEXT
{
   uint32_t heapOffset;
   uint32_t pushOffset;
};

struct VkDescriptorMappingSourceIndirectAddressEXT
{
   uint32_t pushOffset;
   uint32_t addressOffset;
};

struct VkDescriptorMappingSourceShaderRecordIndexEXT
{
   uint32_t heapOffset;
   uint32_t shaderRecordOffset;
   uint32_t heapIndexStride;
   uint32_t heapArrayStride;
   const VkSamplerCreateInfo* pEmbeddedSampler;
   VkBool32 useCombinedImageSamplerIndex;
   uint32_t samplerHeapOffset;
   uint32_t samplerShaderRecordOffset;
   uint32_t samplerHeapIndexStride;
   uint32_t samplerHeapArrayStride;
};

union VkDescriptorMappingSourceDataEXT
{
   VkDescriptorMappingSourceConstantOffsetEXT constantOffset;
   VkDescriptorMappingSourcePushIndexEXT pushIndex;
   VkDescriptorMappingSourceIndirectIndexEXT indirectIndex;
   VkDescriptorMappingSourceIndirectIndexArrayEXT indirectIndexArray;
   VkDescriptorMappingSourceHeapDataEXT heapData;
   uint32_t pushDataOffset;
   uint32_t pushAddressOffset;
   VkDescriptorMappingSourceIndirectAddressEXT indirectAddress;
   VkDescriptorMappingSourceShaderRecordIndexEXT shaderRecordIndex;
   uint32_t shaderRecordDataOffset;
   uint32_t shaderRecordAddressOffset;
};

struct VkDescriptorSetAndBindingMappingEXT
{
   VkStructureType sType;
   const void* pNext;
   uint32_t descriptorSet;
   uint32_t firstBinding;
   uint32_t bindingCount;
   VkSpirvResourceTypeFlagsEXT resourceMask;
   VkDescriptorMappingSourceEXT source;
   VkDescriptorMappingSourceDataEXT sourceData;
};

struct VkShaderDescriptorSetAndBindingMappingInfoEXT
{
   VkStructureType sType;
   const void* pNext;
   uint32_t mappingCount;
   const VkDescriptorSetAndBindingMappingEXT* pMappings;
};

using PFN_vkWriteSamplerDescriptorsEXT = VkResult(VKAPI_PTR*)(VkDevice device, uint32_t count, const VkSamplerCreateInfo* samplers, const VkHostAddressRangeEXT* descriptors);
using PFN_vkWriteResourceDescriptorsEXT = VkResult(VKAPI_PTR*)(VkDevice device, uint32_t count, const VkResourceDescriptorInfoEXT* resources, const VkHostAddressRangeEXT* descriptors);
using PFN_vkCmdBindSamplerHeapEXT = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info);
using PFN_vkCmdBindResourceHeapEXT = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info);
using PFN_vkCmdPushDataEXT = void(VKAPI_PTR*)(VkCommandBuffer command_buffer, const VkPushDataInfoEXT* info);
using PFN_vkGetPhysicalDeviceDescriptorSizeEXT = VkDeviceSize(VKAPI_PTR*)(VkPhysicalDevice physical_device, VkDescriptorType type);
#endif
