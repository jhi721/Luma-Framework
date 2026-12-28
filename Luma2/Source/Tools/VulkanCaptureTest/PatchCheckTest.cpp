// Which patched shaders Luma refuses for a game's Vulkan device and pipelines, checked without a driver. Requirements.cmd builds it. Exit code: the failures.

#include <cstdio>
#include <initializer_list>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"
#include "Shaders/Vulkan/VulkanPatchCheck.hpp"

using namespace Luma;
using Hooks::Vulkan::ShaderSupport;

namespace {
int failures = 0;

void Check(bool passed, const std::string& name, std::string_view found = {})
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name.c_str());
   if (!passed && !found.empty())
      std::printf("       found: %.*s\n", int(found.size()), found.data());
   failures += passed ? 0 : 1;
}

// ---- The device ----

// All that recipes can add, and what has no requirement but Vulkan 1.0
const std::vector<std::string> CAPABILITIES = {"Geometry", "Int16", "Int64", "Float64", "ImageGatherExtended", "StorageImageMultisample", "ImageMSArray", "ImageCubeArray",
   "SampledCubeArray", "SampleRateShading", "InterpolationFunction", "MinLod", "MultiViewport", "StorageImageReadWithoutFormat", "StorageImageWriteWithoutFormat", "ShaderLayer",
   "ShaderViewportIndex", "ShaderViewportIndexLayerEXT", "Float16", "Int8", "DotProduct", "DotProductInput4x8BitPacked", "GroupNonUniform", "GroupNonUniformVote",
   "GroupNonUniformArithmetic", "GroupNonUniformBallot", "GroupNonUniformShuffle", "GroupNonUniformQuad"};
const std::vector<std::string> FREE_CAPABILITIES = {"Shader", "Matrix", "Sampled1D", "Image1D", "SampledBuffer", "ImageBuffer", "ImageQuery", "DerivativeControl", "StorageImageExtendedFormats"};
const std::vector<std::string> EXTENSIONS = {"SPV_KHR_storage_buffer_storage_class", "SPV_EXT_shader_viewport_index_layer", "SPV_KHR_integer_dot_product"};

struct Device
{
   VkPhysicalDeviceFeatures features = {};
   const void* chain = nullptr;
   std::vector<const char*> extensions;
   uint32_t version = VK_API_VERSION_1_0;
   VkPhysicalDeviceSubgroupProperties subgroups = {};
   bool features2 = false; // In the chain

   ShaderSupport Get() const
   {
      const VkPhysicalDeviceFeatures2 chained = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = const_cast<void*>(chain), .features = features};
      const VkDeviceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
         .pNext = features2 ? &chained : chain,
         .enabledExtensionCount = uint32_t(extensions.size()),
         .ppEnabledExtensionNames = extensions.data(),
         .pEnabledFeatures = features2 ? nullptr : &features};
      return Hooks::Vulkan::GetShaderSupport(info, version, subgroups, 8);
   }
};

// Those of the capabilities and extensions a device has
std::set<std::string> GetSupported(const Device& device)
{
   const ShaderSupport support = device.Get();
   std::set<std::string> supported;
   for (const std::string& name : CAPABILITIES)
   {
      if (Hooks::Vulkan::FindMissing(support, std::span(&name, 1), {}, {}).empty())
         supported.insert(name);
   }
   for (const std::string& name : EXTENSIONS)
   {
      if (Hooks::Vulkan::FindMissing(support, {}, std::span(&name, 1), {}).empty())
         supported.insert(name);
   }
   return supported;
}

void CheckSupported(const char* what, const Device& device, const std::set<std::string>& wanted)
{
   const std::set<std::string> supported = GetSupported(device);
   std::string found;
   for (const std::string& name : supported)
      found += name + " ";
   Check(supported == wanted, std::string("device: ") + what, found);
}

void CheckDevice()
{
   using Features = VkPhysicalDeviceFeatures;
   CheckSupported("nothing on, nothing of what needs something", {}, {});
   Check(Hooks::Vulkan::FindMissing(Device().Get(), FREE_CAPABILITIES, {}, {}).empty(), "device: what each one has");

   struct
   {
      const char* name;
      VkBool32 Features::* feature;
      std::set<std::string> capabilities;
   } const features[] = {
      {"geometryShader", &Features::geometryShader, {"Geometry"}},
      {"shaderInt16", &Features::shaderInt16, {"Int16"}},
      {"shaderInt64", &Features::shaderInt64, {"Int64"}},
      {"shaderFloat64", &Features::shaderFloat64, {"Float64"}},
      {"shaderImageGatherExtended", &Features::shaderImageGatherExtended, {"ImageGatherExtended"}},
      {"shaderStorageImageMultisample", &Features::shaderStorageImageMultisample, {"StorageImageMultisample", "ImageMSArray"}},
      {"imageCubeArray", &Features::imageCubeArray, {"ImageCubeArray", "SampledCubeArray"}},
      {"sampleRateShading", &Features::sampleRateShading, {"SampleRateShading", "InterpolationFunction"}},
      {"shaderResourceMinLod", &Features::shaderResourceMinLod, {"MinLod"}},
      {"multiViewport", &Features::multiViewport, {"MultiViewport"}},
      {"shaderStorageImageReadWithoutFormat", &Features::shaderStorageImageReadWithoutFormat, {"StorageImageReadWithoutFormat"}},
      {"shaderStorageImageWriteWithoutFormat", &Features::shaderStorageImageWriteWithoutFormat, {"StorageImageWriteWithoutFormat"}},
   };

   for (const auto& [name, feature, capabilities] : features)
   {
      Device device;
      device.features.*feature = VK_TRUE;
      CheckSupported(name, device, capabilities);
      device.features2 = true;
      CheckSupported((std::string(name) + " in the chain").c_str(), device, capabilities);
      Check(Hooks::Vulkan::FindMissing(Device().Get(), {{*capabilities.begin()}}, {}, {}).contains(name), std::string("device: the reason names ") + name);
   }

   const VkPhysicalDeviceVulkan12Features outputs = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .shaderOutputLayer = VK_TRUE};
   CheckSupported("shaderOutputLayer", {.chain = &outputs}, {"ShaderLayer"});
   const VkPhysicalDeviceVulkan12Features viewports = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .shaderOutputViewportIndex = VK_TRUE};
   CheckSupported("shaderOutputViewportIndex", {.chain = &viewports}, {"ShaderViewportIndex"});
   const VkPhysicalDeviceVulkan12Features half = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .shaderFloat16 = VK_TRUE};
   CheckSupported("shaderFloat16 of Vulkan 1.2", {.chain = &half}, {"Float16"});
   const VkPhysicalDeviceShaderFloat16Int8Features bytes = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES, .shaderInt8 = VK_TRUE};
   CheckSupported("shaderInt8 of the extension", {.chain = &bytes}, {"Int8"});
   const VkPhysicalDeviceVulkan13Features dot13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .shaderIntegerDotProduct = VK_TRUE};
   CheckSupported("shaderIntegerDotProduct of Vulkan 1.3", {.chain = &dot13}, {"DotProduct", "DotProductInput4x8BitPacked"});
   const VkPhysicalDeviceShaderIntegerDotProductFeatures dot = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES, .shaderIntegerDotProduct = VK_TRUE};
   CheckSupported("the same of its extension", {.chain = &dot, .extensions = {VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME}},
      {"DotProduct", "DotProductInput4x8BitPacked", "SPV_KHR_integer_dot_product"});

   CheckSupported("VK_EXT_shader_viewport_index_layer", {.extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME}},
      {"ShaderViewportIndexLayerEXT", "ShaderLayer", "ShaderViewportIndex", "SPV_EXT_shader_viewport_index_layer"});
   CheckSupported("VK_KHR_format_feature_flags2", {.extensions = {VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME}}, {"StorageImageReadWithoutFormat", "StorageImageWriteWithoutFormat"});
   CheckSupported("VK_KHR_storage_buffer_storage_class", {.extensions = {VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_EXTENSION_NAME}}, {"SPV_KHR_storage_buffer_storage_class"});
   CheckSupported("Vulkan 1.1", {.version = VK_API_VERSION_1_1}, {"SPV_KHR_storage_buffer_storage_class"});
   CheckSupported("Vulkan 1.2", {.version = VK_API_VERSION_1_2}, {"SPV_KHR_storage_buffer_storage_class", "SPV_EXT_shader_viewport_index_layer"});
   CheckSupported("Vulkan 1.3", {.version = VK_API_VERSION_1_3},
      {"SPV_KHR_storage_buffer_storage_class", "SPV_EXT_shader_viewport_index_layer", "SPV_KHR_integer_dot_product", "StorageImageReadWithoutFormat", "StorageImageWriteWithoutFormat"});

   for (const auto& [operation, name] : {std::pair(VK_SUBGROUP_FEATURE_BASIC_BIT, "GroupNonUniform"), std::pair(VK_SUBGROUP_FEATURE_VOTE_BIT, "GroupNonUniformVote"),
           std::pair(VK_SUBGROUP_FEATURE_ARITHMETIC_BIT, "GroupNonUniformArithmetic"), std::pair(VK_SUBGROUP_FEATURE_BALLOT_BIT, "GroupNonUniformBallot"),
           std::pair(VK_SUBGROUP_FEATURE_SHUFFLE_BIT, "GroupNonUniformShuffle"), std::pair(VK_SUBGROUP_FEATURE_QUAD_BIT, "GroupNonUniformQuad")})
      CheckSupported(name, {.subgroups = {.supportedOperations = VkSubgroupFeatureFlags(operation)}}, {name});

   const std::string unknown[] = {"NewerThanLuma"}, unknown_extension[] = {"SPV_NEW_one"};
   const std::string error = Hooks::Vulkan::FindMissing(Device().Get(), unknown, unknown_extension, {});
   Check(error.contains("capability NewerThanLuma, which Luma doesn't know") && error.contains("extension SPV_NEW_one, which Luma doesn't know"), "device: refused by name when it isn't in the tables", error);
   constexpr uint32_t MULTI_VIEWPORT[] = {1, 57};
   const std::string brought[] = {"Geometry"};
   Check(Hooks::Vulkan::FindMissing(Device().Get(), brought, {}, MULTI_VIEWPORT).empty(), "device: what another capability of the shader brings along isn't asked for");
}

// ---- The shaders ----

// The ids of a module with what the checks look at. It isn't valid SPIR-V otherwise.
enum Id : uint32_t
{
   MAIN = 1,
   VOID_TYPE,
   FLOAT,
   HALF,
   LANE,
   CONSTANT,
   VALUE,
   POINTER,
   FIRST_VARIABLE = 20,
};

struct Shader
{
   uint32_t model = 4; // Fragment
   std::vector<uint32_t> capabilities = {1};
   std::vector<uint32_t> inputs; // By location
   std::vector<uint32_t> outputs;
   bool blend_source = false; // The second output of location 0

   struct Image
   {
      uint32_t dimension = 1; // 2D
      uint32_t samples = 0;
      uint32_t sampled = 1;
      uint32_t set = Resources::Bindings::VULKAN_SET;
   };

   std::optional<Image> image;
   std::vector<std::vector<uint32_t>> code; // Each an op and its operands

   std::vector<uint8_t> Get() const
   {
      using namespace Shaders::Spirv;
      constexpr uint32_t INPUT = 1, OUTPUT = 3;
      std::vector<uint32_t> words = {MAGIC, 0x10500, 0, 100, 0};
      for (const uint32_t capability : capabilities)
         Append(words, OP_CAPABILITY, {capability});
      const size_t variables = inputs.size() + outputs.size() + (blend_source ? 1 : 0);
      std::vector<uint32_t> interface_ids = MakeString("main");
      for (uint32_t i = 0; i < variables; i++)
         interface_ids.push_back(FIRST_VARIABLE + i);
      Append(words, OP_ENTRY_POINT, {model, MAIN}, interface_ids);
      uint32_t id = FIRST_VARIABLE;
      for (const std::vector<uint32_t>* locations : {&inputs, &outputs})
      {
         for (const uint32_t location : *locations)
            Append(words, OP_DECORATE, {id++, LOCATION, location});
      }
      if (blend_source)
      {
         Append(words, OP_DECORATE, {id, LOCATION, 0});
         Append(words, OP_DECORATE, {id++, INDEX, 1});
      }
      constexpr uint32_t IMAGE_TYPE = 50, IMAGE_POINTER = 51, IMAGE_VARIABLE = 52;
      if (image)
      {
         Append(words, OP_NAME, {IMAGE_VARIABLE}, MakeString("added"));
         Append(words, OP_DECORATE, {IMAGE_VARIABLE, DESCRIPTOR_SET, image->set});
         Append(words, OP_DECORATE, {IMAGE_VARIABLE, BINDING, Resources::Bindings::VULKAN_FIRST_TEXTURE});
      }
      Append(words, OP_TYPE_VOID, {VOID_TYPE});
      Append(words, OP_TYPE_FLOAT, {FLOAT, 32});
      Append(words, OP_TYPE_FLOAT, {HALF, 16});
      Append(words, OP_CONSTANT, {FLOAT, CONSTANT, 0});
      Append(words, OP_TYPE_POINTER, {10, INPUT, FLOAT});
      Append(words, OP_TYPE_POINTER, {11, OUTPUT, FLOAT});
      for (uint32_t i = 0; i < variables; i++)
         Append(words, OP_VARIABLE, {i < inputs.size() ? 10u : 11u, FIRST_VARIABLE + i, i < inputs.size() ? INPUT : OUTPUT});
      if (image)
      {
         Append(words, OP_TYPE_IMAGE, {IMAGE_TYPE, FLOAT, image->dimension, 0, 0, image->samples, image->sampled, 0});
         Append(words, OP_TYPE_POINTER, {IMAGE_POINTER, 0, IMAGE_TYPE});
         Append(words, OP_VARIABLE, {IMAGE_POINTER, IMAGE_VARIABLE, 0});
      }
      for (const std::vector<uint32_t>& instruction : code)
         Append(words, instruction[0], {}, std::span(instruction).subspan(1));
      const auto* const bytes = reinterpret_cast<const uint8_t*>(words.data());
      return {bytes, bytes + words.size() * sizeof(uint32_t)};
   }
};

std::string Refuse(const ShaderSupport& support, const Shader& original, const Shader& patched, std::vector<std::string> capabilities = {})
{
   const std::vector<uint8_t> before = original.Get(), after = patched.Get();
   return Shaders::Variants::Vulkan::CheckPatch(support, {.original = before, .patched = after, .capabilities = capabilities});
}

// Refused once, for this reason, without what it needs, and not with it. Nor where the game's shader does it already.
void CheckNeed(const char* what, std::string_view reason, const Shader& patched, bool ShaderSupport::* feature, const ShaderSupport& support = {})
{
   ShaderSupport with = support;
   with.*feature = true;
   const std::string error = Refuse(support, {.model = patched.model}, patched);
   Check(error.contains(reason) && std::ranges::count(error, '\n') == 1 && Refuse(with, {.model = patched.model}, patched).empty() && Refuse(support, patched, patched).empty(), what, error);
}

void CheckShaders()
{
   constexpr uint32_t GROUP_NON_UNIFORM = 61, GROUP_NON_UNIFORM_QUAD = 68, SUBGROUP = CONSTANT;
   constexpr uint32_t OP_ATOMIC_EXCHANGE = 229, OP_BROADCAST = 337, OP_FADD = 350, OP_QUAD_BROADCAST = 365, OP_QUAD_SWAP = 366;
   constexpr uint32_t VERTEX = 0, PIXEL = 4, COMPUTE = 5;
   const ShaderSupport none = {.max_render_targets = 4};
   Check(Refuse(none, {.inputs = {0}, .outputs = {0}}, {.inputs = {0}, .outputs = {0}}).empty(), "shader: the same inputs and outputs");
   std::string error = Refuse(none, {}, {.capabilities = {1, 42}}, {"MinLod"});
   Check(error == "it needs the SPIR-V capability MinLod, which the game's device doesn't have (shaderResourceMinLod)\n", "shader: a capability the device doesn't have", error);
   Check(Refuse(none, {}, {.capabilities = {1, 57}}, {"Geometry", "MultiViewport"}).find("Geometry") == std::string::npos, "shader: one that another added one brings along");

   // Inputs and outputs
   for (const uint32_t model : {VERTEX, PIXEL})
   {
      error = Refuse(none, {.model = model, .inputs = {0, 2}}, {.model = model, .inputs = {0, 2, 3}});
      Check(error.contains("the input at location 3,") && error.contains(model == VERTEX ? "vertex input" : "the stage before") && std::ranges::count(error, '\n') == 1,
         model == VERTEX ? "vertex shader: an input of its own" : "pixel shader: an input of its own", error);
   }
   Check(Refuse(none, {.outputs = {0}}, {.outputs = {0, 3}}).empty(), "pixel shader: an output more, which is discarded without its attachment");
   error = Refuse(none, {.outputs = {0}}, {.outputs = {0, 4}});
   Check(error.contains("the output at location 4, and the device has 4"), "pixel shader: an output the device doesn't have", error);
   error = Refuse(none, {.outputs = {0}, .blend_source = true}, {.outputs = {0, 1}, .blend_source = true});
   Check(error.contains("second source"), "pixel shader: an output next to the second blend source", error);
   Check(Refuse(none, {.outputs = {0}, .blend_source = true}, {.outputs = {0}, .blend_source = true}).empty(), "pixel shader: the game's own second source");
   Check(Refuse(none, {.model = VERTEX, .outputs = {0}}, {.model = VERTEX, .outputs = {0, 9}}).empty(), "vertex shader: an output that nothing reads");

   // Luma's descriptor set
   for (const uint32_t dimension : {0u, 1u, 2u, 3u})
      Check(Refuse(none, {}, {.image = Shader::Image{.dimension = dimension}}).empty(), "texture: one Luma binds, of dimension " + std::to_string(dimension));
   error = Refuse(none, {}, {.image = Shader::Image{.samples = 1}});
   Check(error == "\"added\" is a texture with samples: Luma only binds textures without samples, cbuffers and samplers\n", "texture: with samples", error);
   error = Refuse(none, {}, {.image = Shader::Image{.dimension = 5}});
   Check(error.contains("\"added\" is a typed buffer:"), "texture: a typed buffer", error);
   error = Refuse(none, {}, {.model = COMPUTE, .image = Shader::Image{.sampled = 2}});
   Check(error.contains("\"added\" is written to"), "texture: one it writes to", error);
   const Shader typed_buffer = {.image = Shader::Image{.dimension = 5}};
   Check(Refuse(none, typed_buffer, typed_buffer).empty(), "texture: the game's own, at Luma's binding");

   // What no capability tells. The game's set, as those Luma's set has are refused anyway.
   const Shader::Image written = {.sampled = 2, .set = 0};
   CheckNeed("pixel shader: writes", "fragmentStoresAndAtomics", {.image = written}, &ShaderSupport::pixel_shader_writes);
   CheckNeed("vertex shader: writes", "vertexPipelineStoresAndAtomics", {.model = VERTEX, .image = written}, &ShaderSupport::vertex_pipeline_writes);
   Check(Refuse(none, {.model = COMPUTE}, {.model = COMPUTE, .image = written}).empty(), "compute shader: writes need nothing");
   const auto exchange = [&](uint32_t storage) {
      return Shader{.model = COMPUTE, .code = {{Shaders::Spirv::OP_TYPE_POINTER, POINTER, storage, FLOAT}, {Shaders::Spirv::OP_VARIABLE, POINTER, LANE, storage}, {OP_ATOMIC_EXCHANGE, FLOAT, VALUE, LANE, CONSTANT, CONSTANT, CONSTANT}}};
   };
   CheckNeed("compute shader: exchanges floats in a texture", "shaderImageFloat32Atomics", exchange(11), &ShaderSupport::image_float_atomics);
   CheckNeed("compute shader: exchanges floats in a buffer", "shaderBufferFloat32Atomics", exchange(2), &ShaderSupport::buffer_float_atomics);
   CheckNeed("compute shader: exchanges floats in shared memory", "shaderSharedFloat32Atomics", exchange(4), &ShaderSupport::shared_float_atomics);

   const std::vector<uint32_t> group = {1, GROUP_NON_UNIFORM, GROUP_NON_UNIFORM_QUAD};
   const Shader pixel_group = {.capabilities = {1, 64}};
   error = Refuse(ShaderSupport{.subgroup_stages = VK_SHADER_STAGE_COMPUTE_BIT}, {}, pixel_group);
   Check(error.contains("uses subgroups in ps_spirv") && error.contains("subgroupSupportedStages"), "subgroups: not in this stage", error);
   Check(Refuse(ShaderSupport{.subgroup_stages = VK_SHADER_STAGE_FRAGMENT_BIT}, {}, pixel_group).empty() && Refuse(none, pixel_group, pixel_group).empty(), "subgroups: in this one, or the game's own");
   const ShaderSupport all_stages = {.subgroup_stages = VK_SHADER_STAGE_ALL};
   const Shader quads = {.model = VERTEX, .capabilities = group, .code = {{OP_QUAD_SWAP, FLOAT, VALUE, SUBGROUP, CONSTANT, CONSTANT}}};
   CheckNeed("subgroups: quads in a vertex shader", "subgroupQuadOperationsInAllStages", quads, &ShaderSupport::subgroup_quads_in_all_stages, all_stages);
   for (const uint32_t model : {PIXEL, COMPUTE})
   {
      Shader with_quads = quads;
      with_quads.model = model;
      Check(Refuse(all_stages, {.model = model}, with_quads).empty(), "subgroups: quads where they always are, model " + std::to_string(model));
   }
   CheckNeed("subgroups: 16 bit numbers", "shaderSubgroupExtendedTypes", {.capabilities = group, .code = {{OP_FADD, HALF, VALUE, SUBGROUP, 0, CONSTANT}}}, &ShaderSupport::subgroup_extended_types, all_stages);
   for (const uint32_t op : {OP_BROADCAST, OP_QUAD_BROADCAST})
   {
      CheckNeed("subgroups: a lane that isn't constant", "subgroupBroadcastDynamicId", {.capabilities = group, .code = {{op, FLOAT, VALUE, SUBGROUP, CONSTANT, LANE}}},
         &ShaderSupport::subgroup_dynamic_broadcast, all_stages);
      Check(Refuse(all_stages, {}, {.capabilities = group, .code = {{op, FLOAT, VALUE, SUBGROUP, CONSTANT, CONSTANT}}}).empty(), "subgroups: a constant lane");
   }
}
} // namespace

int main()
{
   CheckDevice();
   CheckShaders();
   return failures;
}
