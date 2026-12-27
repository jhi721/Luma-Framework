#include "Shaders/Vulkan/VulkanPipelineCopy.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <optional>
#include <span>
#include <utility>

#include "Shaders/ShaderSpirv.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
namespace {
using Utils::Vulkan::FindInChain;

constexpr VkPipelineCreateFlags DROPPED_FLAGS =
   VK_PIPELINE_CREATE_DERIVATIVE_BIT | VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT;
// One of its shaders is only named by an identifier: the driver may have it compiled, and has to be allowed not to
constexpr VkPipelineCreateFlags IDENTIFIED_FLAGS = DROPPED_FLAGS & ~VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;

constexpr VkPipelineCreateFlags LIBRARY_FLAGS =
   VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT | VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;

constexpr VkGraphicsPipelineLibraryFlagsEXT VERTEX_INPUT = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
constexpr VkGraphicsPipelineLibraryFlagsEXT PRE_RASTERIZATION = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
constexpr VkGraphicsPipelineLibraryFlagsEXT FRAGMENT_SHADER = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
constexpr VkGraphicsPipelineLibraryFlagsEXT FRAGMENT_OUTPUT = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;

VkGraphicsPipelineLibraryFlagsEXT GetSubsets(const VkGraphicsPipelineCreateInfo& info)
{
   if (const auto* library = FindInChain<VkGraphicsPipelineLibraryCreateInfoEXT>(info.pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT))
      return library->flags;
   return IsLibrary(info) || !GetLibraries(info).empty() ? 0 : ALL_SUBSETS;
}

// The subsets a dynamic state is of: it says nothing about the others'
VkGraphicsPipelineLibraryFlagsEXT GetSubsets(VkDynamicState state)
{
   switch (state)
   {
   case VK_DYNAMIC_STATE_VERTEX_INPUT_EXT:
   case VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE:
   case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY:
   case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE: return VERTEX_INPUT;
   case VK_DYNAMIC_STATE_VIEWPORT:
   case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT:
   case VK_DYNAMIC_STATE_SCISSOR:
   case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT:
   case VK_DYNAMIC_STATE_LINE_WIDTH:
   case VK_DYNAMIC_STATE_DEPTH_BIAS:
   case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE:
   case VK_DYNAMIC_STATE_CULL_MODE:
   case VK_DYNAMIC_STATE_FRONT_FACE:
   case VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE:
   case VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT:
   case VK_DYNAMIC_STATE_POLYGON_MODE_EXT:
   case VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT:
   case VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT: return PRE_RASTERIZATION;
   case VK_DYNAMIC_STATE_DEPTH_BOUNDS:
   case VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE:
   case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP:
   case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK:
   case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK:
   case VK_DYNAMIC_STATE_STENCIL_REFERENCE:
   case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE:
   case VK_DYNAMIC_STATE_STENCIL_OP: return FRAGMENT_SHADER;
   case VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT:
   case VK_DYNAMIC_STATE_SAMPLE_MASK_EXT:
   case VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT:
   case VK_DYNAMIC_STATE_ALPHA_TO_ONE_ENABLE_EXT: return FRAGMENT_SHADER | FRAGMENT_OUTPUT;
   case VK_DYNAMIC_STATE_BLEND_CONSTANTS:
   case VK_DYNAMIC_STATE_LOGIC_OP_EXT:
   case VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT:
   case VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT:
   case VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT:
   case VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT:
   case VK_DYNAMIC_STATE_COLOR_BLEND_ADVANCED_EXT:
   case VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT: return FRAGMENT_OUTPUT;
   default: return ALL_SUBSETS;
   }
}

bool IsIdentified(const VkPipelineShaderStageCreateInfo& stage)
{
   return !Tracking::Vulkan::GetIdentifier(stage).empty();
}

// The sampler a binding of descriptor heaps has built in, null for a source without one
const VkSamplerCreateInfo** GetEmbeddedSampler(VkDescriptorSetAndBindingMappingEXT& mapping)
{
   switch (mapping.source)
   {
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT: return &mapping.sourceData.constantOffset.pEmbeddedSampler;
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT: return &mapping.sourceData.pushIndex.pEmbeddedSampler;
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_EXT: return &mapping.sourceData.indirectIndex.pEmbeddedSampler;
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT: return &mapping.sourceData.indirectIndexArray.pEmbeddedSampler;
   case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_SHADER_RECORD_INDEX_EXT: return &mapping.sourceData.shaderRecordIndex.pEmbeddedSampler;
   default: return nullptr;
   }
}

// Takes the structure out of a copied chain
template <typename Info>
Info* Extract(const void*& chain, VkStructureType type)
{
   VkBaseOutStructure* last = nullptr;
   for (auto* info = static_cast<VkBaseOutStructure*>(const_cast<void*>(chain)); info; last = info, info = info->pNext)
   {
      if (info->sType != type)
         continue;
      if (last)
         last->pNext = info->pNext;
      else
         chain = info->pNext;
      return reinterpret_cast<Info*>(info);
   }
   return nullptr;
}

// Its generated commands bind it by an index in a set of the game's own pipelines
constexpr const char* PICKED_BY_GPU = "the GPU picks it for device generated commands";

struct Copier
{
   PipelineCopy& target;
   Arena& arena = target.arena;
   std::span<const VkDynamicState> dynamic; // The arrays of these are ignored: they may be garbage
   VkPipelineCreateFlags dropped = DROPPED_FLAGS;
   std::string error; // The first one

   void Refuse(std::string reason)
   {
      if (error.empty())
         error = std::move(reason);
   }

   bool IsDynamic(VkDynamicState state) const { return std::ranges::contains(dynamic, state); }

   // Null for a dynamic one
   template <typename Value>
   Value* CopyStatic(VkDynamicState state, const Value* values, uint32_t count)
   {
      return IsDynamic(state) ? nullptr : arena.Copy(values, count);
   }

   // `fix` copies the arrays a structure points to
   template <typename Info, typename Fix>
   VkBaseOutStructure* CopyInfo(const VkBaseInStructure* info, Fix&& fix)
   {
      Info* copy = arena.Copy(reinterpret_cast<const Info*>(info), 1);
      fix(*copy);
      return reinterpret_cast<VkBaseOutStructure*>(copy);
   }

   template <typename Info>
   VkBaseOutStructure* CopyInfo(const VkBaseInStructure* info)
   {
      return CopyInfo<Info>(info, [](Info&) {});
   }

   // Where the shader's bindings are in the descriptor heaps, with the samplers that are part of it
   const VkDescriptorSetAndBindingMappingEXT* CopyMappings(const VkDescriptorSetAndBindingMappingEXT* mappings, uint32_t count)
   {
      VkDescriptorSetAndBindingMappingEXT* copies = arena.Copy(mappings, count);
      for (uint32_t i = 0; copies && i < count; i++)
      {
         copies[i].pNext = CopyChain(copies[i].pNext);
         if (const VkSamplerCreateInfo** sampler = GetEmbeddedSampler(copies[i]))
            *sampler = CopyState(*sampler);
      }
      return copies;
   }

   // Null for one that isn't copied: it only reports to the game, or it's refused
   VkBaseOutStructure* CopyChained(const VkBaseInStructure* info)
   {
      switch (uint32_t(info->sType)) // Some are of extensions newer than the headers
      {
      case VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO: return nullptr;
      case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO:
         return CopyInfo<VkPipelineRenderingCreateInfo>(info, [&](auto& copy) {
            if (target.subsets & FRAGMENT_OUTPUT)
               copy.pColorAttachmentFormats = arena.Copy(copy.pColorAttachmentFormats, copy.colorAttachmentCount);
            else
               copy = {.sType = copy.sType, .viewMask = copy.viewMask};
         });
      case VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR:
         return CopyInfo<VkPipelineCreateFlags2CreateInfoKHR>(info, [&](auto& copy) {
            if (copy.flags & (VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT | VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_NV))
               Refuse(PICKED_BY_GPU);
            copy.flags &= ~VkPipelineCreateFlags2KHR(dropped);
            // They replace the create info's flags
            target.uses_descriptor_buffers = (copy.flags & VK_PIPELINE_CREATE_2_DESCRIPTOR_BUFFER_BIT_EXT) != 0;
            target.uses_descriptor_heaps = (copy.flags & VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT) != 0;
         });
      case VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT: return CopyInfo<VkPipelineRobustnessCreateInfoEXT>(info);
      case VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO_KHR:
         if (!(target.subsets & FRAGMENT_OUTPUT))
            return nullptr;
         return CopyInfo<VkRenderingAttachmentLocationInfoKHR>(info, [&](auto& copy) { copy.pColorAttachmentLocations = arena.Copy(copy.pColorAttachmentLocations, copy.colorAttachmentCount); });
      case VK_STRUCTURE_TYPE_RENDERING_INPUT_ATTACHMENT_INDEX_INFO_KHR:
         if (!(target.subsets & FRAGMENT_SHADER))
            return nullptr;
         return CopyInfo<VkRenderingInputAttachmentIndexInfoKHR>(info, [&](auto& copy) {
            copy.pColorAttachmentInputIndices = arena.Copy(copy.pColorAttachmentInputIndices, copy.colorAttachmentCount);
            copy.pDepthInputAttachmentIndex = arena.Copy(copy.pDepthInputAttachmentIndex, 1);
            copy.pStencilInputAttachmentIndex = arena.Copy(copy.pStencilInputAttachmentIndex, 1);
         });
      case VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD:
         if (!(target.subsets & FRAGMENT_OUTPUT))
            return nullptr;
         return CopyInfo<VkAttachmentSampleCountInfoAMD>(info, [&](auto& copy) { copy.pColorAttachmentSamples = arena.Copy(copy.pColorAttachmentSamples, copy.colorAttachmentCount); });
      case VK_STRUCTURE_TYPE_MULTIVIEW_PER_VIEW_ATTRIBUTES_INFO_NVX: return CopyInfo<VkMultiviewPerViewAttributesInfoNVX>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_COMPILER_CONTROL_CREATE_INFO_AMD: return CopyInfo<VkPipelineCompilerControlCreateInfoAMD>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR: return CopyInfo<VkPipelineFragmentShadingRateStateCreateInfoKHR>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_ENUM_STATE_CREATE_INFO_NV: return CopyInfo<VkPipelineFragmentShadingRateEnumStateCreateInfoNV>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_REPRESENTATIVE_FRAGMENT_TEST_STATE_CREATE_INFO_NV: return CopyInfo<VkPipelineRepresentativeFragmentTestStateCreateInfoNV>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_DISCARD_RECTANGLE_STATE_CREATE_INFO_EXT:
         if (!(target.subsets & PRE_RASTERIZATION))
            return nullptr;
         return CopyInfo<VkPipelineDiscardRectangleStateCreateInfoEXT>(info, [&](auto& copy) { copy.pDiscardRectangles = CopyStatic(VK_DYNAMIC_STATE_DISCARD_RECTANGLE_EXT, copy.pDiscardRectangles, copy.discardRectangleCount); });
      // The results of an earlier compilation, which was of the game's formats
      case VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR: return nullptr;
      // Of the stages
      case VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO: // Instead of a module (VK_KHR_maintenance5)
         return CopyInfo<VkShaderModuleCreateInfo>(info, [&](auto& copy) { copy.pCode = target.code_arena.Copy(copy.pCode, copy.codeSize / sizeof(uint32_t)); });
      case VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT:
         return CopyInfo<VkShaderDescriptorSetAndBindingMappingInfoEXT>(info, [&](auto& copy) { copy.pMappings = CopyMappings(copy.pMappings, copy.mappingCount); });
      case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO: return CopyInfo<VkPipelineShaderStageRequiredSubgroupSizeCreateInfo>(info);
      case VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT:
      case VK_STRUCTURE_TYPE_SHADER_MODULE_VALIDATION_CACHE_CREATE_INFO_EXT:
      case VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT: return nullptr;
      case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT:
         return CopyInfo<VkPipelineShaderStageModuleIdentifierCreateInfoEXT>(info, [&](auto& copy) { copy.pIdentifier = arena.Copy(copy.pIdentifier, copy.identifierSize); });
      // Of the samplers built into descriptor heap bindings
      case VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO: return CopyInfo<VkSamplerReductionModeCreateInfo>(info);
      case VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT: return CopyInfo<VkSamplerCustomBorderColorCreateInfoEXT>(info);
      case VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT: return CopyInfo<VkSamplerBorderColorComponentMappingCreateInfoEXT>(info);
      // Of the fixed state
      case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR:
         return CopyInfo<VkPipelineVertexInputDivisorStateCreateInfoKHR>(info, [&](auto& copy) { copy.pVertexBindingDivisors = arena.Copy(copy.pVertexBindingDivisors, copy.vertexBindingDivisorCount); });
      case VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO: return CopyInfo<VkPipelineTessellationDomainOriginStateCreateInfo>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT: return CopyInfo<VkPipelineViewportDepthClipControlCreateInfoEXT>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT: return CopyInfo<VkPipelineRasterizationDepthClipStateCreateInfoEXT>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_KHR: return CopyInfo<VkPipelineRasterizationLineStateCreateInfoKHR>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_STREAM_CREATE_INFO_EXT: return CopyInfo<VkPipelineRasterizationStateStreamCreateInfoEXT>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT: return CopyInfo<VkPipelineRasterizationConservativeStateCreateInfoEXT>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT: return CopyInfo<VkPipelineRasterizationProvokingVertexStateCreateInfoEXT>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_RASTERIZATION_ORDER_AMD: return CopyInfo<VkPipelineRasterizationStateRasterizationOrderAMD>(info);
      case VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT: return CopyInfo<VkDepthBiasRepresentationInfoEXT>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_ADVANCED_STATE_CREATE_INFO_EXT: return CopyInfo<VkPipelineColorBlendAdvancedStateCreateInfoEXT>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT:
         return CopyInfo<VkPipelineColorWriteCreateInfoEXT>(info, [&](auto& copy) { copy.pColorWriteEnables = CopyStatic(VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT, copy.pColorWriteEnables, copy.attachmentCount); });
      case VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT:
         return CopyInfo<VkPipelineSampleLocationsStateCreateInfoEXT>(info, [&](auto& copy) {
            VkSampleLocationsInfoEXT& locations = copy.sampleLocationsInfo;
            if (!copy.sampleLocationsEnable && !IsDynamic(VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_ENABLE_EXT))
               locations = {.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT}; // Ignored
            locations.pSampleLocations = CopyStatic(VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT, locations.pSampleLocations, locations.sampleLocationsCount);
         });
      case VK_STRUCTURE_TYPE_PIPELINE_COVERAGE_REDUCTION_STATE_CREATE_INFO_NV: return CopyInfo<VkPipelineCoverageReductionStateCreateInfoNV>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_COVERAGE_TO_COLOR_STATE_CREATE_INFO_NV: return CopyInfo<VkPipelineCoverageToColorStateCreateInfoNV>(info);
      case VK_STRUCTURE_TYPE_PIPELINE_COVERAGE_MODULATION_STATE_CREATE_INFO_NV:
         return CopyInfo<VkPipelineCoverageModulationStateCreateInfoNV>(info, [&](auto& copy) { copy.pCoverageModulationTable = CopyStatic(VK_DYNAMIC_STATE_COVERAGE_MODULATION_TABLE_NV, copy.pCoverageModulationTable, copy.coverageModulationTableCount); });
      case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLAMP_CONTROL_CREATE_INFO_EXT:
         return CopyInfo<VkPipelineViewportDepthClampControlCreateInfoEXT>(info, [&](auto& copy) {
            const bool ignored = copy.depthClampMode != VK_DEPTH_CLAMP_MODE_USER_DEFINED_RANGE_EXT || IsDynamic(VK_DYNAMIC_STATE_DEPTH_CLAMP_RANGE_EXT);
            copy.pDepthClampRange = ignored ? nullptr : arena.Copy(copy.pDepthClampRange, 1);
         });
      case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_W_SCALING_STATE_CREATE_INFO_NV:
         return CopyInfo<VkPipelineViewportWScalingStateCreateInfoNV>(info, [&](auto& copy) { copy.pViewportWScalings = CopyStatic(VK_DYNAMIC_STATE_VIEWPORT_W_SCALING_NV, copy.pViewportWScalings, copy.viewportCount); });
      case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SWIZZLE_STATE_CREATE_INFO_NV:
         return CopyInfo<VkPipelineViewportSwizzleStateCreateInfoNV>(info, [&](auto& copy) { copy.pViewportSwizzles = CopyStatic(VK_DYNAMIC_STATE_VIEWPORT_SWIZZLE_NV, copy.pViewportSwizzles, copy.viewportCount); });
      case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_EXCLUSIVE_SCISSOR_STATE_CREATE_INFO_NV:
         return CopyInfo<VkPipelineViewportExclusiveScissorStateCreateInfoNV>(info, [&](auto& copy) { copy.pExclusiveScissors = CopyStatic(VK_DYNAMIC_STATE_EXCLUSIVE_SCISSOR_NV, copy.pExclusiveScissors, copy.exclusiveScissorCount); });
      case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_SHADING_RATE_IMAGE_STATE_CREATE_INFO_NV:
         return CopyInfo<VkPipelineViewportShadingRateImageStateCreateInfoNV>(info, [&](auto& copy) {
            VkShadingRatePaletteNV* palettes = CopyStatic(VK_DYNAMIC_STATE_VIEWPORT_SHADING_RATE_PALETTE_NV, copy.pShadingRatePalettes, copy.viewportCount);
            for (uint32_t i = 0; palettes && i < copy.viewportCount; i++)
               palettes[i].pShadingRatePaletteEntries = arena.Copy(palettes[i].pShadingRatePaletteEntries, palettes[i].shadingRatePaletteEntryCount);
            copy.pShadingRatePalettes = palettes;
         });
      case VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_COARSE_SAMPLE_ORDER_STATE_CREATE_INFO_NV:
         return CopyInfo<VkPipelineViewportCoarseSampleOrderStateCreateInfoNV>(info, [&](auto& copy) {
            VkCoarseSampleOrderCustomNV* orders = CopyStatic(VK_DYNAMIC_STATE_VIEWPORT_COARSE_SAMPLE_ORDER_NV, copy.pCustomSampleOrders, copy.customSampleOrderCount);
            for (uint32_t i = 0; orders && i < copy.customSampleOrderCount; i++)
               orders[i].pSampleLocations = arena.Copy(orders[i].pSampleLocations, orders[i].sampleLocationCount);
            copy.pCustomSampleOrders = orders;
         });
      // The caller's: what's made of the copy isn't always one
      case VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR:
      case VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT: return nullptr;
      default: target.left_out = std::format("a structure of its create info is newer than Luma (VkStructureType {})", uint32_t(info->sType)); return nullptr;
      }
   }

   const void* CopyChain(const void* chain)
   {
      VkBaseOutStructure head = {};
      VkBaseOutStructure* last = &head;
      for (const auto* info = static_cast<const VkBaseInStructure*>(chain); info; info = info->pNext)
      {
         if (VkBaseOutStructure* copy = CopyChained(info))
         {
            copy->pNext = nullptr;
            last->pNext = copy;
            last = copy;
         }
      }
      return head.pNext;
   }

   template <typename Info>
   Info* CopyState(const Info* info)
   {
      Info* copy = arena.Copy(info, 1);
      if (copy)
         copy->pNext = CopyChain(copy->pNext);
      return copy;
   }

   VkPipelineShaderStageCreateInfo CopyStage(const VkPipelineShaderStageCreateInfo& info)
   {
      if (info.module == VK_NULL_HANDLE && !Tracking::Vulkan::GetInlineCode(info) && !IsIdentified(info))
         Refuse("one of its shaders comes without its code");
      VkPipelineShaderStageCreateInfo copy = info;
      copy.pNext = CopyChain(info.pNext);
      // First, for SetModule: the code or its identifier, then the bindings
      auto* const mappings = Extract<VkShaderDescriptorSetAndBindingMappingInfoEXT>(copy.pNext, VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT);
      auto* const code = Extract<VkShaderModuleCreateInfo>(copy.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
      auto* const identifier =
         Extract<VkPipelineShaderStageModuleIdentifierCreateInfoEXT>(copy.pNext, VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT);
      const auto put_first = [&](auto* chained) {
         if (chained)
         {
            chained->pNext = copy.pNext;
            copy.pNext = chained;
         }
      };
      put_first(mappings);
      put_first(identifier);
      put_first(code);
      copy.pName = arena.Copy(info.pName, std::strlen(info.pName) + 1);
      if (VkSpecializationInfo* constants = arena.Copy(info.pSpecializationInfo, 1))
      {
         constants->pMapEntries = arena.Copy(constants->pMapEntries, constants->mapEntryCount);
         constants->pData = arena.Copy(static_cast<const std::byte*>(constants->pData), constants->dataSize);
         copy.pSpecializationInfo = constants;
      }
      return copy;
   }
};
} // namespace

uint32_t GetPushDataEnd(const VkPipelineShaderStageCreateInfo& stage, uint32_t code_end)
{
   uint32_t end = code_end;
   const auto* info = FindInChain<VkShaderDescriptorSetAndBindingMappingInfoEXT>(stage.pNext, VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT);
   for (const VkDescriptorSetAndBindingMappingEXT& mapping : info ? std::span(info->pMappings, info->mappingCount) : std::span<const VkDescriptorSetAndBindingMappingEXT>())
   {
      const VkDescriptorMappingSourceDataEXT& data = mapping.sourceData;
      constexpr uint32_t INDEX = sizeof(uint32_t);
      constexpr uint32_t ADDRESS = sizeof(VkDeviceAddress);
      switch (mapping.source)
      {
      case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT: end = std::max({end, data.pushIndex.pushOffset + INDEX, data.pushIndex.samplerPushOffset + INDEX}); break;
      case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_EXT: end = std::max({end, data.indirectIndex.pushOffset + ADDRESS, data.indirectIndex.samplerPushOffset + ADDRESS}); break;
      case VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_INDIRECT_INDEX_ARRAY_EXT:
         end = std::max({end, data.indirectIndexArray.pushOffset + ADDRESS, data.indirectIndexArray.samplerPushOffset + ADDRESS});
         break;
      case VK_DESCRIPTOR_MAPPING_SOURCE_RESOURCE_HEAP_DATA_EXT: end = std::max(end, data.heapData.pushOffset + INDEX); break;
      case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_ADDRESS_EXT: end = std::max(end, data.pushAddressOffset + ADDRESS); break;
      case VK_DESCRIPTOR_MAPPING_SOURCE_INDIRECT_ADDRESS_EXT: end = std::max(end, data.indirectAddress.pushOffset + ADDRESS); break;
      case VK_DESCRIPTOR_MAPPING_SOURCE_PUSH_DATA_EXT: end = UINT32_MAX; break; // Up to the size of the constant buffer: all of it, to be sure
      default: break;
      }
   }
   return end;
}

bool SetModule(VkPipelineShaderStageCreateInfo& stage, VkShaderModule module, bool is_patch, std::span<const VkDescriptorSetAndBindingMappingEXT> added, Arena& arena)
{
   const auto* next = static_cast<const VkBaseInStructure*>(stage.pNext);
   while (next && (next->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO || next->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT))
      next = next->pNext;
   stage.module = module;
   if (!is_patch) // Those keep the game's entry point
      stage.pName = "main";
   stage.pNext = next;
   if (added.empty())
      return true;
   std::vector<VkDescriptorSetAndBindingMappingEXT> mappings;
   if (next && next->sType == VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT)
   {
      const auto& info = *reinterpret_cast<const VkShaderDescriptorSetAndBindingMappingInfoEXT*>(next);
      mappings.assign(info.pMappings, info.pMappings + info.mappingCount);
      next = next->pNext;
   }
   for (const VkDescriptorSetAndBindingMappingEXT& mapping : added)
   {
      const auto overlaps = [&](const VkDescriptorSetAndBindingMappingEXT& other) {
         return other.descriptorSet == mapping.descriptorSet &&
            (mapping.firstBinding >= other.firstBinding ? mapping.firstBinding - other.firstBinding < other.bindingCount : other.firstBinding - mapping.firstBinding < mapping.bindingCount);
      };
      if (std::ranges::any_of(mappings, overlaps))
         return false;
      mappings.push_back(mapping);
   }
   const VkShaderDescriptorSetAndBindingMappingInfoEXT info = {.sType = VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT,
      .pNext = next,
      .mappingCount = uint32_t(mappings.size()),
      .pMappings = arena.Copy(mappings.data(), mappings.size())};
   stage.pNext = arena.Copy(&info, 1);
   return true;
}

std::span<const VkPipeline> GetLibraries(const VkGraphicsPipelineCreateInfo& info)
{
   const auto* libraries = FindInChain<VkPipelineLibraryCreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
   return libraries ? std::span(libraries->pLibraries, libraries->libraryCount) : std::span<const VkPipeline>();
}

std::expected<std::unique_ptr<PipelineCopy>, std::string> CopyPipeline(const VkGraphicsPipelineCreateInfo& info, UsedState used)
{
   auto copy = std::make_unique<PipelineCopy>();
   Copier copier = {*copy};
   copy->subsets = GetSubsets(info);
   const auto has = [&](VkGraphicsPipelineLibraryFlagsEXT subset) { return (copy->subsets & subset) != 0; };
   VkGraphicsPipelineCreateInfo& graphics = copy->graphics;
   const uint32_t stage_count = has(PRE_RASTERIZATION | FRAGMENT_SHADER) ? info.stageCount : 0;
   if (std::ranges::any_of(std::span(info.pStages, stage_count), IsIdentified))
      copier.dropped = IDENTIFIED_FLAGS;
   graphics = {.sType = info.sType, .flags = info.flags & ~copier.dropped, .basePipelineIndex = -1};
   if (info.flags & VK_PIPELINE_CREATE_INDIRECT_BINDABLE_BIT_NV)
      copier.Refuse(PICKED_BY_GPU);
   copy->uses_descriptor_buffers = (info.flags & VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT) != 0;
   // One that's linked names the whole pipeline's
   if (has(PRE_RASTERIZATION | FRAGMENT_SHADER) || !IsLibrary(info))
      graphics.layout = info.layout;
   if (has(PRE_RASTERIZATION | FRAGMENT_SHADER | FRAGMENT_OUTPUT))
   {
      graphics.renderPass = info.renderPass;
      graphics.subpass = info.subpass;
   }
   if (VkPipelineDynamicStateCreateInfo* state = copy->subsets ? copier.CopyState(info.pDynamicState) : nullptr)
   {
      state->pDynamicStates = copy->arena.Copy(state->pDynamicStates, state->dynamicStateCount);
      copier.dynamic = {state->pDynamicStates, state->dynamicStateCount};
      graphics.pDynamicState = state;
   }
   graphics.pNext = copier.CopyChain(info.pNext);
   if (const auto* rendering = Extract<VkPipelineRenderingCreateInfo>(graphics.pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO))
      copy->rendering = *rendering;
   if (info.renderPass == VK_NULL_HANDLE)
      used.outputs = Tracking::Vulkan::GetRenderingOutputs(info);

   VkShaderStageFlags stages = 0;
   for (uint32_t i = 0; i < stage_count; i++)
   {
      // Its libraries may have the others
      const VkPipelineShaderStageCreateInfo& stage = info.pStages[i];
      if (!has(stage.stage == VK_SHADER_STAGE_FRAGMENT_BIT ? FRAGMENT_SHADER : PRE_RASTERIZATION))
         continue;
      copy->stages.push_back(copier.CopyStage(stage));
      stages |= stage.stage;
   }

   // Vulkan ignores some of the pointers, which then may be garbage too
   const bool mesh = (stages & VK_SHADER_STAGE_MESH_BIT_EXT) != 0;
   if (has(VERTEX_INPUT) && !mesh && !copier.IsDynamic(VK_DYNAMIC_STATE_VERTEX_INPUT_EXT))
   {
      if (VkPipelineVertexInputStateCreateInfo* state = copier.CopyState(info.pVertexInputState))
      {
         state->pVertexBindingDescriptions = copy->arena.Copy(state->pVertexBindingDescriptions, state->vertexBindingDescriptionCount);
         state->pVertexAttributeDescriptions = copy->arena.Copy(state->pVertexAttributeDescriptions, state->vertexAttributeDescriptionCount);
         graphics.pVertexInputState = state;
      }
   }
   if (has(VERTEX_INPUT) && !mesh)
      graphics.pInputAssemblyState = copier.CopyState(info.pInputAssemblyState);
   if (stages & VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT)
      graphics.pTessellationState = copier.CopyState(info.pTessellationState);
   if (has(PRE_RASTERIZATION))
      graphics.pRasterizationState = copier.CopyState(info.pRasterizationState);
   const bool rasterizes = !graphics.pRasterizationState || !graphics.pRasterizationState->rasterizerDiscardEnable || copier.IsDynamic(VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE);
   if (rasterizes)
   {
      if (VkPipelineViewportStateCreateInfo* state = has(PRE_RASTERIZATION) ? copier.CopyState(info.pViewportState) : nullptr)
      {
         const bool dynamic_viewports = copier.IsDynamic(VK_DYNAMIC_STATE_VIEWPORT) || copier.IsDynamic(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT);
         const bool dynamic_scissors = copier.IsDynamic(VK_DYNAMIC_STATE_SCISSOR) || copier.IsDynamic(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT);
         state->pViewports = dynamic_viewports ? nullptr : copy->arena.Copy(state->pViewports, state->viewportCount);
         state->pScissors = dynamic_scissors ? nullptr : copy->arena.Copy(state->pScissors, state->scissorCount);
         graphics.pViewportState = state;
      }
      if (VkPipelineMultisampleStateCreateInfo* state = has(FRAGMENT_SHADER | FRAGMENT_OUTPUT) ? copier.CopyState(info.pMultisampleState) : nullptr)
      {
         state->pSampleMask = copier.CopyStatic(VK_DYNAMIC_STATE_SAMPLE_MASK_EXT, state->pSampleMask, (std::max(uint32_t(state->rasterizationSamples), 1u) + 31) / 32);
         graphics.pMultisampleState = state;
      }
      if (has(FRAGMENT_SHADER) && used.outputs.depth_stencil)
         graphics.pDepthStencilState = copier.CopyState(info.pDepthStencilState);
      if (VkPipelineColorBlendStateCreateInfo* state = has(FRAGMENT_OUTPUT) && used.outputs.colors ? copier.CopyState(info.pColorBlendState) : nullptr)
      {
         const bool dynamic_attachments = copier.IsDynamic(VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT) && copier.IsDynamic(VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT) &&
            copier.IsDynamic(VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT) && (!used.advanced_blending || copier.IsDynamic(VK_DYNAMIC_STATE_COLOR_BLEND_ADVANCED_EXT));
         state->pAttachments = dynamic_attachments ? nullptr : copy->arena.Copy(state->pAttachments, state->attachmentCount);
         graphics.pColorBlendState = state;
      }
   }
   if (!copier.error.empty())
      return std::unexpected(std::move(copier.error));
   return copy;
}

std::expected<std::unique_ptr<PipelineCopy>, std::string> CopyPipeline(const VkComputePipelineCreateInfo& info)
{
   auto copy = std::make_unique<PipelineCopy>();
   Copier copier = {*copy};
   copy->compute = true;
   copy->uses_descriptor_buffers = (info.flags & VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT) != 0;
   // Its only shader is always replaced, also one that's only named by an identifier: the driver has to compile Luma's
   copy->compute_info = info;
   copy->compute_info.pNext = copier.CopyChain(info.pNext);
   copy->compute_info.flags &= ~copier.dropped;
   copy->compute_info.basePipelineHandle = VK_NULL_HANDLE;
   copy->compute_info.basePipelineIndex = -1;
   copy->stages.push_back(copier.CopyStage(info.stage));
   if (!copier.error.empty())
      return std::unexpected(std::move(copier.error));
   return copy;
}

void AddCode(PipelineCopy& copy, const std::function<StoredCode(std::string_view identifier)>& find)
{
   bool added = false, all = true;
   for (VkPipelineShaderStageCreateInfo& stage : copy.stages)
   {
      const std::string_view identifier = Tracking::Vulkan::GetIdentifier(stage);
      if (identifier.empty())
         continue;
      const StoredCode::View view = find(identifier).Read();
      const std::span<const uint32_t> code = Spirv::GetWords(view);
      all &= !code.empty();
      if (code.empty())
         continue;
      Extract<VkPipelineShaderStageModuleIdentifierCreateInfoEXT>(stage.pNext, VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT);
      const VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .pNext = stage.pNext, .codeSize = code.size_bytes(), .pCode = copy.code_arena.Copy(code.data(), code.size())};
      stage.pNext = copy.arena.Copy(&info, 1);
      added = true;
   }
   if (!added || !all)
      return;
   copy.graphics.flags &= ~DROPPED_FLAGS;
   for (auto* info = static_cast<VkBaseOutStructure*>(const_cast<void*>(copy.graphics.pNext)); info; info = info->pNext)
   {
      if (info->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR)
         reinterpret_cast<VkPipelineCreateFlags2CreateInfoKHR*>(info)->flags &= ~VkPipelineCreateFlags2KHR(DROPPED_FLAGS);
   }
}

void StoreCode(PipelineCopy& copy)
{
   std::vector<StoredCode> stored(copy.stages.size());
   for (size_t i = 0; i < stored.size(); i++)
   {
      const VkShaderModuleCreateInfo* const info = Tracking::Vulkan::GetInlineCode(copy.stages[i]);
      if (!info)
         continue;
      const std::span<const uint8_t> code(reinterpret_cast<const uint8_t*>(info->pCode), info->codeSize);
      stored[i] = KeepCode(Utils::Hash::CRC32(code), code);
      // The copy keeps its own then
      if (stored[i].IsEmpty() || copy.stages[i].pNext != info)
         return;
   }
   for (size_t i = 0; i < stored.size(); i++)
   {
      if (stored[i].IsEmpty())
         continue;
      VkShaderModuleCreateInfo info = *Tracking::Vulkan::GetInlineCode(copy.stages[i]);
      info.pCode = nullptr;
      copy.stages[i].pNext = copy.arena.Copy(&info, 1);
   }
   copy.stored_code = std::move(stored);
   copy.code_arena = {};
}

LoadedStages::LoadedStages(const PipelineCopy& copy) : stages(copy.stages)
{
   infos.reserve(copy.stored_code.size());
   for (size_t i = 0; i < copy.stored_code.size(); i++)
   {
      if (copy.stored_code[i].IsEmpty())
         continue;
      const std::span<const uint32_t> words = Spirv::GetWords(code.emplace_back(copy.stored_code[i].Read()));
      if (words.empty())
      {
         error = "there's no memory to read its code";
         return;
      }
      VkShaderModuleCreateInfo& info = infos.emplace_back(*Tracking::Vulkan::GetInlineCode(stages[i]));
      info.pCode = words.data();
      stages[i].pNext = &info;
   }
}

std::unique_ptr<PipelineCopy> MergePipeline(std::vector<std::shared_ptr<const PipelineCopy>> parts)
{
   auto merged = std::make_unique<PipelineCopy>();
   Copier copier = {*merged};
   VkGraphicsPipelineCreateInfo& graphics = merged->graphics;
   graphics = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .basePipelineIndex = -1};
   VkPipelineCreateFlags2KHR flags = 0;
   bool has_flags2 = false;
   std::vector<VkDynamicState> dynamic;
   const auto take = [](auto& target, auto source) {
      if (!target)
         target = source;
   };
   for (const std::shared_ptr<const PipelineCopy>& part : parts)
   {
      const VkGraphicsPipelineCreateInfo& info = part->graphics;
      take(graphics.layout, info.layout);
      if (info.renderPass != VK_NULL_HANDLE)
      {
         graphics.renderPass = info.renderPass;
         graphics.subpass = info.subpass;
      }
      take(graphics.pVertexInputState, info.pVertexInputState);
      take(graphics.pInputAssemblyState, info.pInputAssemblyState);
      take(graphics.pTessellationState, info.pTessellationState);
      take(graphics.pViewportState, info.pViewportState);
      take(graphics.pRasterizationState, info.pRasterizationState);
      take(graphics.pMultisampleState, info.pMultisampleState);
      take(graphics.pDepthStencilState, info.pDepthStencilState);
      take(graphics.pColorBlendState, info.pColorBlendState);
      if (part->rendering && (!merged->rendering || (part->subsets & FRAGMENT_OUTPUT)))
         merged->rendering = part->rendering;
      merged->stages.insert(merged->stages.end(), part->stages.begin(), part->stages.end());
      merged->stored_code.insert(merged->stored_code.end(), part->stored_code.begin(), part->stored_code.end());
      merged->stored_code.resize(merged->stages.size());
      merged->uses_descriptor_buffers |= part->uses_descriptor_buffers;
      merged->uses_descriptor_heaps |= part->uses_descriptor_heaps;
      if (!part->left_out.empty())
         merged->left_out = part->left_out;
      for (const VkDynamicState state : info.pDynamicState ? std::span(info.pDynamicState->pDynamicStates, info.pDynamicState->dynamicStateCount) : std::span<const VkDynamicState>())
      {
         if ((GetSubsets(state) & part->subsets) && !std::ranges::contains(dynamic, state))
            dynamic.push_back(state);
      }
      // Each structure once: those of several parts have to be the same in all
      const auto* own_flags = FindInChain<VkPipelineCreateFlags2CreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR);
      flags |= own_flags ? own_flags->flags : info.flags;
      has_flags2 |= own_flags != nullptr;
      for (auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
      {
         if (chain == reinterpret_cast<const VkBaseInStructure*>(own_flags) || FindInChain<VkBaseInStructure>(graphics.pNext, chain->sType))
            continue;
         if (VkBaseOutStructure* copy = copier.CopyChained(chain))
         {
            copy->pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(graphics.pNext));
            graphics.pNext = copy;
         }
      }
   }
   flags &= ~VkPipelineCreateFlags2KHR(LIBRARY_FLAGS);
   if (has_flags2)
   {
      const VkPipelineCreateFlags2CreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR, .pNext = graphics.pNext, .flags = flags};
      graphics.pNext = merged->arena.Copy(&info, 1);
   }
   else
      graphics.flags = VkPipelineCreateFlags(flags);
   if (!dynamic.empty())
   {
      const VkPipelineDynamicStateCreateInfo info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
         .dynamicStateCount = uint32_t(dynamic.size()),
         .pDynamicStates = merged->arena.Copy(dynamic.data(), dynamic.size())};
      graphics.pDynamicState = merged->arena.Copy(&info, 1);
   }
   merged->parts = std::move(parts);
   return merged;
}
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
