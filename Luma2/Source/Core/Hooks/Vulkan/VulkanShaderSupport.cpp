#include "Hooks/Vulkan/VulkanShaderSupport.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <iterator>
#include <string_view>

#include "Hooks/Vulkan/VulkanUpscalerFeatures.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
using Utils::Vulkan::FindInChain;

// One of the ways a device has a capability or an extension: any of them is enough
struct Way
{
   uint32_t version = 0; // Each device of this version on
   const char* extension = nullptr;
   VkBool32 VkPhysicalDeviceFeatures::* feature = nullptr;
   VkSubgroupFeatureFlags subgroups = 0; // subgroupSupportedOperations
   // A feature of the create info's chain
   VkStructureType type = VK_STRUCTURE_TYPE_MAX_ENUM;
   size_t offset = 0;
};

struct Requirement
{
   std::string_view name;
   std::string_view needs;
   std::array<Way, 3> ways;
};

constexpr Way ALWAYS = {.version = VK_API_VERSION_1_0};

constexpr Requirement OfFeature(std::string_view name, std::string_view needs, VkBool32 VkPhysicalDeviceFeatures::* feature)
{
   return {name, needs, {Way{.feature = feature}}};
}

constexpr Requirement OfSubgroups(std::string_view name, std::string_view needs, VkSubgroupFeatureFlagBits operation)
{
   return {name, needs, {Way{.subgroups = VkSubgroupFeatureFlags(operation)}}};
}

constexpr Way InChain(VkStructureType type, size_t offset)
{
   return {.type = type, .offset = offset};
}

constexpr Way INTEGER_DOT_PRODUCT_1_3 = InChain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, offsetof(VkPhysicalDeviceVulkan13Features, shaderIntegerDotProduct));
constexpr Way INTEGER_DOT_PRODUCT = InChain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES, offsetof(VkPhysicalDeviceShaderIntegerDotProductFeatures, shaderIntegerDotProduct));
constexpr Way VIEWPORT_LAYER = {.extension = VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME};

// The specification's "Capabilities" table (appendix "Vulkan Environment for SPIR-V", made from vk.xml's `spirvcapabilities`), of what recipes can add:
// what isn't here is refused. For ShaderLayer and ShaderViewportIndex the extension stands for the features ("Extension Feature Aliases").
constexpr Requirement CAPABILITIES[] = {
   {"Matrix", "", {ALWAYS}},
   {"Shader", "", {ALWAYS}},
   {"InputAttachment", "", {ALWAYS}},
   {"Sampled1D", "", {ALWAYS}},
   {"Image1D", "", {ALWAYS}},
   {"SampledBuffer", "", {ALWAYS}},
   {"ImageBuffer", "", {ALWAYS}},
   {"ImageQuery", "", {ALWAYS}},
   {"DerivativeControl", "", {ALWAYS}},
   {"StorageImageExtendedFormats", "", {ALWAYS}},
   OfFeature("Geometry", "geometryShader", &VkPhysicalDeviceFeatures::geometryShader),
   OfFeature("Tessellation", "tessellationShader", &VkPhysicalDeviceFeatures::tessellationShader),
   OfFeature("Float64", "shaderFloat64", &VkPhysicalDeviceFeatures::shaderFloat64),
   OfFeature("Int64", "shaderInt64", &VkPhysicalDeviceFeatures::shaderInt64),
   OfFeature("Int16", "shaderInt16", &VkPhysicalDeviceFeatures::shaderInt16),
   OfFeature("ImageGatherExtended", "shaderImageGatherExtended", &VkPhysicalDeviceFeatures::shaderImageGatherExtended),
   OfFeature("StorageImageMultisample", "shaderStorageImageMultisample", &VkPhysicalDeviceFeatures::shaderStorageImageMultisample),
   OfFeature("ImageMSArray", "shaderStorageImageMultisample", &VkPhysicalDeviceFeatures::shaderStorageImageMultisample),
   OfFeature("ImageCubeArray", "imageCubeArray", &VkPhysicalDeviceFeatures::imageCubeArray),
   OfFeature("SampledCubeArray", "imageCubeArray", &VkPhysicalDeviceFeatures::imageCubeArray),
   OfFeature("SampleRateShading", "sampleRateShading", &VkPhysicalDeviceFeatures::sampleRateShading),
   OfFeature("InterpolationFunction", "sampleRateShading", &VkPhysicalDeviceFeatures::sampleRateShading),
   OfFeature("MinLod", "shaderResourceMinLod", &VkPhysicalDeviceFeatures::shaderResourceMinLod),
   OfFeature("MultiViewport", "multiViewport", &VkPhysicalDeviceFeatures::multiViewport),
   {"StorageImageReadWithoutFormat", "shaderStorageImageReadWithoutFormat, VK_KHR_format_feature_flags2 or Vulkan 1.3",
      {Way{.feature = &VkPhysicalDeviceFeatures::shaderStorageImageReadWithoutFormat}, Way{.extension = VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME}, Way{.version = VK_API_VERSION_1_3}}},
   {"StorageImageWriteWithoutFormat", "shaderStorageImageWriteWithoutFormat, VK_KHR_format_feature_flags2 or Vulkan 1.3",
      {Way{.feature = &VkPhysicalDeviceFeatures::shaderStorageImageWriteWithoutFormat}, Way{.extension = VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME}, Way{.version = VK_API_VERSION_1_3}}},
   {"ShaderLayer", "shaderOutputLayer",
      {InChain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, offsetof(VkPhysicalDeviceVulkan12Features, shaderOutputLayer)), VIEWPORT_LAYER}},
   {"ShaderViewportIndex", "shaderOutputViewportIndex",
      {InChain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, offsetof(VkPhysicalDeviceVulkan12Features, shaderOutputViewportIndex)), VIEWPORT_LAYER}},
   {"ShaderViewportIndexLayerEXT", "VK_EXT_shader_viewport_index_layer", {VIEWPORT_LAYER, Way{.extension = VK_NV_VIEWPORT_ARRAY_2_EXTENSION_NAME}}},
   {"Float16", "shaderFloat16",
      {InChain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, offsetof(VkPhysicalDeviceVulkan12Features, shaderFloat16)),
         InChain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, offsetof(VkPhysicalDeviceShaderFloat16Int8Features, shaderFloat16)),
         Way{.extension = VK_AMD_GPU_SHADER_HALF_FLOAT_EXTENSION_NAME}}},
   {"Int8", "shaderInt8",
      {InChain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, offsetof(VkPhysicalDeviceVulkan12Features, shaderInt8)),
         InChain(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, offsetof(VkPhysicalDeviceShaderFloat16Int8Features, shaderInt8))}},
   {"DotProduct", "shaderIntegerDotProduct", {INTEGER_DOT_PRODUCT_1_3, INTEGER_DOT_PRODUCT}},
   {"DotProductInputAll", "shaderIntegerDotProduct", {INTEGER_DOT_PRODUCT_1_3, INTEGER_DOT_PRODUCT}},
   {"DotProductInput4x8Bit", "shaderIntegerDotProduct", {INTEGER_DOT_PRODUCT_1_3, INTEGER_DOT_PRODUCT}},
   {"DotProductInput4x8BitPacked", "shaderIntegerDotProduct", {INTEGER_DOT_PRODUCT_1_3, INTEGER_DOT_PRODUCT}},
   OfSubgroups("GroupNonUniform", "Vulkan 1.1 with VK_SUBGROUP_FEATURE_BASIC_BIT", VK_SUBGROUP_FEATURE_BASIC_BIT),
   OfSubgroups("GroupNonUniformVote", "Vulkan 1.1 with VK_SUBGROUP_FEATURE_VOTE_BIT", VK_SUBGROUP_FEATURE_VOTE_BIT),
   OfSubgroups("GroupNonUniformArithmetic", "Vulkan 1.1 with VK_SUBGROUP_FEATURE_ARITHMETIC_BIT", VK_SUBGROUP_FEATURE_ARITHMETIC_BIT),
   OfSubgroups("GroupNonUniformBallot", "Vulkan 1.1 with VK_SUBGROUP_FEATURE_BALLOT_BIT", VK_SUBGROUP_FEATURE_BALLOT_BIT),
   OfSubgroups("GroupNonUniformShuffle", "Vulkan 1.1 with VK_SUBGROUP_FEATURE_SHUFFLE_BIT", VK_SUBGROUP_FEATURE_SHUFFLE_BIT),
   OfSubgroups("GroupNonUniformShuffleRelative", "Vulkan 1.1 with VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT", VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT),
   OfSubgroups("GroupNonUniformClustered", "Vulkan 1.1 with VK_SUBGROUP_FEATURE_CLUSTERED_BIT", VK_SUBGROUP_FEATURE_CLUSTERED_BIT),
   OfSubgroups("GroupNonUniformQuad", "Vulkan 1.1 with VK_SUBGROUP_FEATURE_QUAD_BIT", VK_SUBGROUP_FEATURE_QUAD_BIT),
};
static_assert(std::size(CAPABILITIES) <= decltype(ShaderSupport::capabilities)().size());

// The appendix's "SPIR-V Extensions" table (`spirvextensions`), the same
constexpr Requirement EXTENSIONS[] = {
   {"SPV_KHR_storage_buffer_storage_class", "VK_KHR_storage_buffer_storage_class or Vulkan 1.1",
      {Way{.extension = VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_EXTENSION_NAME}, Way{.version = VK_API_VERSION_1_1}}},
   {"SPV_EXT_shader_viewport_index_layer", "VK_EXT_shader_viewport_index_layer or Vulkan 1.2", {VIEWPORT_LAYER, Way{.version = VK_API_VERSION_1_2}}},
   {"SPV_KHR_integer_dot_product", "VK_KHR_shader_integer_dot_product or Vulkan 1.3",
      {Way{.extension = VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME}, Way{.version = VK_API_VERSION_1_3}}},
};
static_assert(std::size(EXTENSIONS) <= decltype(ShaderSupport::extensions)().size());

// Capabilities that bring others along ("Implicitly Declares" in the SPIR-V specification, 3.2.30), by the number of the first
struct Implied
{
   uint32_t by;
   std::string_view name;
};

constexpr Implied IMPLIED[] = {
   {12, "Int64"}, // Int64Atomics
   {23, "Tessellation"}, // TessellationPointSize
   {24, "Geometry"}, // GeometryPointSize
   {34, "SampledCubeArray"}, // ImageCubeArray
   {54, "Geometry"}, // GeometryStreams
   {57, "Geometry"}, // MultiViewport
   {62, "GroupNonUniform"}, // GroupNonUniformVote, then the others up to GroupNonUniformQuad
   {63, "GroupNonUniform"},
   {64, "GroupNonUniform"},
   {65, "GroupNonUniform"},
   {66, "GroupNonUniform"},
   {67, "GroupNonUniform"},
   {68, "GroupNonUniform"},
   {5254, "MultiViewport"}, // ShaderViewportIndexLayerEXT
   {5254, "Geometry"},
   {6017, "Int8"}, // DotProductInput4x8Bit
};

std::string Describe(std::string_view kind, std::string_view name, const Requirement* requirement)
{
   if (!requirement)
      return std::format("it needs the SPIR-V {} {}, which Luma doesn't know: the game's device may not have it\n", kind, name);
   return std::format("it needs the SPIR-V {} {}, which the game's device doesn't have ({})\n", kind, name, requirement->needs);
}
} // namespace

ShaderSupport GetShaderSupport(const VkDeviceCreateInfo& info, uint32_t api_version, const VkPhysicalDeviceSubgroupProperties& subgroups, uint32_t max_render_targets)
{
   const VkPhysicalDeviceFeatures2* const features2 = FindInChain<VkPhysicalDeviceFeatures2>(info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
   const VkPhysicalDeviceFeatures features = features2 ? features2->features : (info.pEnabledFeatures ? *info.pEnabledFeatures : VkPhysicalDeviceFeatures{});
   const std::span extensions(info.ppEnabledExtensionNames, info.enabledExtensionCount);
   const auto is_on = [&](VkStructureType type, size_t offset) {
      const VkBaseInStructure* const structure = FindInChain<VkBaseInStructure>(info.pNext, type);
      return structure && GetFeature(structure, offset);
   };
   const auto has = [&](const Requirement& requirement) {
      return std::ranges::any_of(requirement.ways, [&](const Way& way) {
         return (way.version && api_version >= way.version) || (way.feature && features.*way.feature) || (way.subgroups & subgroups.supportedOperations) ||
            (way.extension && std::ranges::contains(extensions, std::string_view(way.extension), [](const char* name) { return std::string_view(name); })) ||
            (way.type != VK_STRUCTURE_TYPE_MAX_ENUM && is_on(way.type, way.offset));
      });
   };
   constexpr VkStructureType FLOAT_ATOMICS = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT;
   constexpr VkStructureType VULKAN_1_2 = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
   ShaderSupport support = {
      .pixel_shader_writes = features.fragmentStoresAndAtomics == VK_TRUE,
      .vertex_pipeline_writes = features.vertexPipelineStoresAndAtomics == VK_TRUE,
      .image_float_atomics = is_on(FLOAT_ATOMICS, offsetof(VkPhysicalDeviceShaderAtomicFloatFeaturesEXT, shaderImageFloat32Atomics)),
      .buffer_float_atomics = is_on(FLOAT_ATOMICS, offsetof(VkPhysicalDeviceShaderAtomicFloatFeaturesEXT, shaderBufferFloat32Atomics)),
      .shared_float_atomics = is_on(FLOAT_ATOMICS, offsetof(VkPhysicalDeviceShaderAtomicFloatFeaturesEXT, shaderSharedFloat32Atomics)),
      .subgroup_dynamic_broadcast = is_on(VULKAN_1_2, offsetof(VkPhysicalDeviceVulkan12Features, subgroupBroadcastDynamicId)),
      .subgroup_extended_types = is_on(VULKAN_1_2, offsetof(VkPhysicalDeviceVulkan12Features, shaderSubgroupExtendedTypes)) ||
         is_on(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES, offsetof(VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures, shaderSubgroupExtendedTypes)),
      .subgroup_quads_in_all_stages = subgroups.quadOperationsInAllStages == VK_TRUE,
      .subgroup_stages = subgroups.supportedStages,
      .max_render_targets = max_render_targets,
   };
   for (size_t i = 0; i < std::size(CAPABILITIES); i++)
      support.capabilities[i] = has(CAPABILITIES[i]);
   for (size_t i = 0; i < std::size(EXTENSIONS); i++)
      support.extensions[i] = has(EXTENSIONS[i]);
   return support;
}

std::string FindMissing(const ShaderSupport& support, std::span<const std::string> capabilities, std::span<const std::string> extensions, std::span<const uint32_t> declared)
{
   std::string missing;
   for (const std::string& name : capabilities)
   {
      if (std::ranges::any_of(IMPLIED, [&](const Implied& implied) { return implied.name == name && std::ranges::contains(declared, implied.by); }))
         continue;
      const auto* const found = std::ranges::find(CAPABILITIES, name, &Requirement::name);
      if (found == std::end(CAPABILITIES))
         missing += Describe("capability", name, nullptr);
      else if (!support.capabilities[size_t(found - CAPABILITIES)])
         missing += Describe("capability", name, found);
   }
   for (const std::string& name : extensions)
   {
      const auto* const found = std::ranges::find(EXTENSIONS, name, &Requirement::name);
      if (found == std::end(EXTENSIONS))
         missing += Describe("extension", name, nullptr);
      else if (!support.extensions[size_t(found - EXTENSIONS)])
         missing += Describe("extension", name, found);
   }
   return missing;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
