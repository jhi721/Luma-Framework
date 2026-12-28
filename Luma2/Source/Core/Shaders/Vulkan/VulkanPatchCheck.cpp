#include "Shaders/Vulkan/VulkanPatchCheck.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include "Resources/ResourceBindings.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"
#include "Shaders/ShaderStages.hpp"

namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
namespace {
// In ShaderStage order
constexpr std::array<uint32_t, STAGE_COUNT> STAGE_FLAGS = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
   VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT};

// What the code does that its device or its pipeline has to allow
struct Usage
{
   std::vector<uint32_t> capabilities;
   bool subgroups = false;
   bool subgroup_quads = false;
   bool subgroup_extended_types = false;
   bool subgroup_dynamic_broadcast = false;
   bool image_float_atomics = false;
   bool buffer_float_atomics = false;
   bool shared_float_atomics = false;
   bool blend_source = false; // The second one, an output of its own
};

Usage ReadUsage(std::span<const uint32_t> words)
{
   using namespace Spirv;
   constexpr uint32_t OP_CONSTANT_TRUE = 41, OP_SPEC_CONSTANT_OP = 52, OP_FUNCTION_PARAMETER = 55, OP_IMAGE_TEXEL_POINTER = 60, OP_IN_BOUNDS_ACCESS_CHAIN = 66,
                      OP_ATOMIC_EXCHANGE = 229, OP_GROUP_NON_UNIFORM_ELECT = 333, OP_GROUP_NON_UNIFORM_BROADCAST = 337, OP_GROUP_NON_UNIFORM_QUAD_BROADCAST = 365,
                      OP_GROUP_NON_UNIFORM_QUAD_SWAP = 366;
   constexpr uint32_t GROUP_NON_UNIFORM = 61, GROUP_NON_UNIFORM_QUAD = 68; // Capabilities, and all between them
   constexpr uint32_t WORKGROUP = 4, IMAGE = 11; // Storage classes
   Usage usage;
   std::unordered_set<uint32_t> constants;
   std::unordered_set<uint32_t> floats;
   std::unordered_set<uint32_t> extended_types;
   std::unordered_map<uint32_t, uint32_t> pointers; // The storage class of a type, and of what has it
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         break;
      at = instruction->GetEnd();
      const std::span<const uint32_t> operands = instruction->operands;
      const uint32_t op = instruction->op;
      if (op == OP_CAPABILITY && !operands.empty())
      {
         usage.capabilities.push_back(operands[0]);
         usage.subgroups |= operands[0] >= GROUP_NON_UNIFORM && operands[0] <= GROUP_NON_UNIFORM_QUAD;
      }
      if (operands.size() < 2)
         continue;
      if (op == OP_DECORATE && operands.size() > 2)
         usage.blend_source |= operands[1] == INDEX && operands[2] == 1;
      else if (op >= OP_CONSTANT_TRUE && op <= OP_SPEC_CONSTANT_OP)
         constants.insert(operands[1]);
      else if (op == OP_TYPE_FLOAT && operands[1] == 32)
         floats.insert(operands[0]);
      else if ((op == OP_TYPE_FLOAT && operands[1] == 16) || (op == OP_TYPE_INT && operands[1] != 32) || (op == OP_TYPE_VECTOR && extended_types.contains(operands[1])))
         extended_types.insert(operands[0]);
      else if (op == OP_TYPE_POINTER)
         pointers[operands[0]] = operands[1];
      else if (op == OP_VARIABLE || op == OP_ACCESS_CHAIN || op == OP_IN_BOUNDS_ACCESS_CHAIN || op == OP_IMAGE_TEXEL_POINTER || op == OP_FUNCTION_PARAMETER)
      {
         if (const auto type = pointers.find(operands[0]); type != pointers.end())
         {
            const uint32_t storage = type->second;
            pointers[operands[1]] = storage;
         }
      }
      else if (op == OP_ATOMIC_EXCHANGE && operands.size() > 2 && floats.contains(operands[0]))
      {
         const auto pointer = pointers.find(operands[2]);
         const uint32_t storage = pointer != pointers.end() ? pointer->second : 0;
         (storage == IMAGE ? usage.image_float_atomics : (storage == WORKGROUP ? usage.shared_float_atomics : usage.buffer_float_atomics)) = true;
      }
      else if (op >= OP_GROUP_NON_UNIFORM_ELECT && op <= OP_GROUP_NON_UNIFORM_QUAD_SWAP)
      {
         const bool is_quad = op == OP_GROUP_NON_UNIFORM_QUAD_BROADCAST || op == OP_GROUP_NON_UNIFORM_QUAD_SWAP;
         const bool is_broadcast = op == OP_GROUP_NON_UNIFORM_QUAD_BROADCAST || op == OP_GROUP_NON_UNIFORM_BROADCAST;
         usage.subgroup_quads |= is_quad;
         usage.subgroup_extended_types |= extended_types.contains(operands[0]);
         usage.subgroup_dynamic_broadcast |= is_broadcast && operands.size() > 4 && !constants.contains(operands[4]);
      }
   }
   return usage;
}

bool Writes(const Spirv::Module& module)
{
   return std::ranges::contains(module.bindings.bindings, Container::BindingType::UnorderedAccess, &Container::Binding::type);
}

// What of Luma's a descriptor in its set can't be, empty for what it binds
std::string_view GetRefusedKind(const Spirv::Descriptor& descriptor)
{
   using enum Spirv::Descriptor::Kind;
   if (descriptor.array)
      return "an array of resources";
   switch (descriptor.kind)
   {
   case Sampler:
   case UniformBuffer: return {};
   case SampledImage:
      if (descriptor.multisampled)
         return "a texture with samples";
      return descriptor.dimension == Spirv::Descriptor::Dimension::Other ? "a texture of another kind" : "";
   case UniformTexelBuffer: return "a typed buffer";
   default: return "written to, or a buffer";
   }
}
} // namespace

std::string CheckPatch(const Hooks::Vulkan::ShaderSupport& support, const PatchedShader& shader)
{
   const Usage before = ReadUsage(Spirv::GetWords(shader.original));
   const Usage after = ReadUsage(Spirv::GetWords(shader.patched));
   const std::optional<Spirv::Module> original = Spirv::Reflect(shader.original);
   const std::optional<Spirv::Module> patched = Spirv::Reflect(shader.patched);
   if (!original || !patched)
      return "it isn't SPIR-V\n";

   std::string errors = Hooks::Vulkan::FindMissing(support, shader.capabilities, shader.extensions, after.capabilities);
   const auto need = [&](bool needed, bool has, std::string_view what, std::string_view feature) {
      if (needed && !has)
         errors += std::format("it {}, which the game's device doesn't have {} for\n", what, feature);
   };
   if (Writes(*patched) && !Writes(*original))
   {
      const StageSet others = patched->stages - StageSet{ShaderStage::Pixel, ShaderStage::Compute, ShaderStage::Amplification, ShaderStage::Mesh};
      need(patched->stages.Has(ShaderStage::Pixel), support.pixel_shader_writes, "writes to a resource in a pixel shader", "fragmentStoresAndAtomics");
      need(others.Any(), support.vertex_pipeline_writes, "writes to a resource in a vertex, tessellation or geometry shader", "vertexPipelineStoresAndAtomics");
   }
   need(after.image_float_atomics && !before.image_float_atomics, support.image_float_atomics, "exchanges floats in a texture", "shaderImageFloat32Atomics");
   need(after.buffer_float_atomics && !before.buffer_float_atomics, support.buffer_float_atomics, "exchanges floats in a buffer", "shaderBufferFloat32Atomics");
   need(after.shared_float_atomics && !before.shared_float_atomics, support.shared_float_atomics, "exchanges floats in shared memory", "shaderSharedFloat32Atomics");
   if (after.subgroups && !before.subgroups)
   {
      for (size_t i = 0; i < STAGE_COUNT; i++)
         need(patched->stages.Has(ShaderStage(i)), support.subgroup_stages & STAGE_FLAGS[i], std::format("uses subgroups in {}", Spirv::GetTarget(ShaderStage(i))), "subgroupSupportedStages");
   }
   if (after.subgroup_quads && !before.subgroup_quads)
      need((patched->stages - StageSet{ShaderStage::Pixel, ShaderStage::Compute}).Any(), support.subgroup_quads_in_all_stages, "uses quads outside of pixel and compute shaders",
         "subgroupQuadOperationsInAllStages");
   need(after.subgroup_extended_types && !before.subgroup_extended_types, support.subgroup_extended_types, "uses subgroups with 8, 16 or 64 bit numbers", "shaderSubgroupExtendedTypes");
   need(after.subgroup_dynamic_broadcast && !before.subgroup_dynamic_broadcast, support.subgroup_dynamic_broadcast, "reads from a lane of the subgroup that isn't constant", "subgroupBroadcastDynamicId");

   for (const Spirv::Descriptor& descriptor : patched->descriptors)
   {
      const auto is_same = [&](const Spirv::Descriptor& other) { return other.space == descriptor.space && other.slot == descriptor.slot; };
      if (descriptor.space != Resources::Bindings::VULKAN_SET || std::ranges::any_of(original->descriptors, is_same))
         continue;
      if (const std::string_view kind = GetRefusedKind(descriptor); !kind.empty())
         errors += std::format("\"{}\" is {}: Luma only binds textures without samples, cbuffers and samplers\n", descriptor.name, kind);
   }

   for (const ShaderStage stage : {ShaderStage::Vertex, ShaderStage::Pixel})
   {
      const std::optional<Spirv::Module> game = Spirv::Reflect(shader.original, stage);
      const std::optional<Spirv::Module> own = Spirv::Reflect(shader.patched, stage);
      if (!game || !own)
         continue;
      const uint32_t inputs = own->inputs & ~game->inputs;
      const uint32_t outputs = own->render_targets & ~game->render_targets;
      for (uint32_t location = 0; location < 32; location++)
      {
         const uint32_t bit = 1u << location;
         if (inputs & bit)
            errors += std::format("it reads the input at location {}, which the game's shader doesn't: {} may not have it\n", location,
               stage == ShaderStage::Vertex ? "the pipeline's vertex input" : "the stage before");
         // One without an attachment is discarded
         if ((outputs & bit) && location >= support.max_render_targets)
            errors += std::format("it writes the output at location {}, and the device has {} of them\n", location, support.max_render_targets);
         else if ((outputs & bit) && before.blend_source)
            errors += std::format("it writes the output at location {}, and the game's shader has a second source to blend with: few devices take both\n", location);
      }
   }
   return errors;
}
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
