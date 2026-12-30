#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "SceneShaders.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"

// The albedo for DLSS Ray Reconstruction's guides ("Luma_Youngblood_RayReconstruction.hlsl"). The forward shaders have it in a local struct, but leave
// black in the fourth target's color, which nothing reads in forward rendering.
namespace Youngblood {
// clang-format off
// The scene's that write that target with an albedo, in the only set with ray traced reflections (0x31). Sorted.
constexpr auto ALBEDO_SHADERS = std::to_array<uint32_t>({
   0x0458F987, 0x107948BB, 0x17877AA5, 0x187488A6, 0x25E0ADA7, 0x27CF6B5B, 0x2EFC1779, 0x35497451, 0x3A9594A3, 0x75CC5842,
   0x83A518FE, 0x8827EC19, 0x93C244C2, 0x99161F2C, 0x9B3FB05B, 0xA4CEEBB3, 0xB9EFBA63, 0xC0A79176, 0xF205F71E, 0xF2C07DFB,
});
// clang-format on
static_assert(std::ranges::is_sorted(ALBEDO_SHADERS));
static_assert(std::ranges::includes(SCENE_SHADERS, ALBEDO_SHADERS)); // PatchScene patches no other

// Output 3 gets sqrt(albedo) in rgb, as the game's deferred shaders write it, and keeps its alpha. None for another shader, or one that isn't as expected.
// The struct is found through output 2, whose first component comes from the struct's third member, the specular color: the albedo is the first one.
// Takes what PatchScaledShader and ClampOutput0 return, and they take its result.
inline std::optional<std::vector<uint32_t>> PatchAlbedo(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   constexpr uint32_t OP_FUNCTION_CALL = 57;
   constexpr uint32_t SQRT = 31; // Of GLSL.std.450
   constexpr uint32_t STORAGE_OUTPUT = 3, STORAGE_FUNCTION = 7;
   constexpr uint32_t ALBEDO_MEMBER = 0, SPECULAR_MEMBER = 2;

   struct Definition
   {
      Instruction instruction;
      size_t function = 0; // Where the one that it's in begins
   };

   if (words.size() <= HEADER_WORDS || !std::ranges::binary_search(ALBEDO_SHADERS, hash))
      return std::nullopt;
   std::unordered_map<uint32_t, Definition> definitions; // By id
   std::unordered_map<uint32_t, uint32_t> locations; // By variable
   std::vector<Instruction> stores, chains;
   uint32_t extended = 0; // GLSL.std.450
   size_t function = 0;
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         return std::nullopt;
      at = instruction->GetEnd();
      const std::span<const uint32_t> operands = instruction->operands;
      switch (instruction->op)
      {
      case OP_EXT_INST_IMPORT:
         if (operands.size() > 1 && GetString(operands.subspan(1)) == "GLSL.std.450")
            extended = operands[0];
         break;
      case OP_DECORATE:
         if (operands.size() == 3 && operands[1] == LOCATION)
            locations[operands[0]] = operands[2];
         break;
      case OP_TYPE_FLOAT:
      case OP_TYPE_VECTOR:
      case OP_TYPE_STRUCT:
      case OP_TYPE_POINTER:
         if (operands.size() > 1)
            definitions[operands[0]] = {.instruction = *instruction};
         break;
      case OP_FUNCTION: function = instruction->begin; break;
      case OP_CONSTANT:
      case OP_VARIABLE:
      case OP_LOAD:
      case OP_COMPOSITE_CONSTRUCT:
      case OP_FUNCTION_CALL:
      case OP_ACCESS_CHAIN:
         if (operands.size() < 3)
            return std::nullopt;
         definitions[operands[1]] = {.instruction = *instruction, .function = function};
         if (instruction->op == OP_ACCESS_CHAIN)
            chains.push_back(*instruction);
         break;
      case OP_STORE:
         if (operands.size() < 2)
            return std::nullopt;
         stores.push_back(*instruction);
         break;
      default: break;
      }
   }

   const auto find = [&definitions](uint32_t id, uint32_t op, size_t operands) -> const Definition* {
      const auto it = definitions.find(id);
      return it != definitions.end() && it->second.instruction.op == op && it->second.instruction.operands.size() >= operands ? &it->second : nullptr;
   };
   const auto is_constant = [&find](uint32_t id, uint32_t value) {
      const Definition* constant = find(id, OP_CONSTANT, 3);
      return constant && constant->instruction.operands.size() == 3 && constant->instruction.operands[2] == value;
   };
   // The vectors that the stores to an output write, null for something else
   const auto find_written = [&](uint32_t location) {
      std::vector<const Definition*> vectors;
      for (const Instruction& store : stores)
      {
         const Definition* variable = find(store.operands[0], OP_VARIABLE, 3);
         const auto decorated = locations.find(store.operands[0]);
         if (variable && variable->instruction.operands[2] == STORAGE_OUTPUT && decorated != locations.end() && decorated->second == location)
            vectors.push_back(find(store.operands[1], OP_COMPOSITE_CONSTRUCT, 6));
      }
      return vectors;
   };

   // Output 2 can be written again after the lighting, from the same struct
   const std::vector<const Definition*> albedo_outputs = find_written(3), specular_outputs = find_written(2);
   if (extended == 0 || albedo_outputs.size() != 1 || specular_outputs.empty())
      return std::nullopt;
   const Definition *albedo_output = albedo_outputs[0], *specular_output = specular_outputs[0];
   if (!albedo_output || !specular_output || albedo_output->function != specular_output->function)
      return std::nullopt;
   const Instruction& output = albedo_output->instruction;
   if (output.operands.size() != 6 || !is_constant(output.operands[2], 0) || !is_constant(output.operands[3], 0) || !is_constant(output.operands[4], 0))
      return std::nullopt;

   // The specular color's x is encoded by a function, whose argument is a copy of it
   const Definition* call = find(specular_output->instruction.operands[2], OP_FUNCTION_CALL, 4);
   if (!call)
      return std::nullopt;
   const Instruction* argument = nullptr;
   for (const Instruction& store : stores)
   {
      if (store.operands[0] == call->instruction.operands[3] && store.begin < call->instruction.begin)
         argument = &store;
   }
   const Definition* specular = argument ? find(argument->operands[1], OP_LOAD, 3) : nullptr;
   const Definition* specular_x = specular ? find(specular->instruction.operands[2], OP_ACCESS_CHAIN, 5) : nullptr;
   if (!specular_x || specular_x->instruction.operands.size() != 5 || !is_constant(specular_x->instruction.operands[3], SPECULAR_MEMBER) || !is_constant(specular_x->instruction.operands[4], 0))
      return std::nullopt;
   const uint32_t inputs = specular_x->instruction.operands[2];
   const Definition* variable = find(inputs, OP_VARIABLE, 3);
   if (!variable || variable->instruction.operands[2] != STORAGE_FUNCTION || variable->function != albedo_output->function)
      return std::nullopt;
   const Definition* pointer = find(variable->instruction.operands[0], OP_TYPE_POINTER, 3);
   const Definition* structure = pointer ? find(pointer->instruction.operands[2], OP_TYPE_STRUCT, 2 + SPECULAR_MEMBER) : nullptr;
   if (!structure)
      return std::nullopt;
   const std::span<const uint32_t> members = structure->instruction.operands.subspan(1);
   const uint32_t float3_type = members[ALBEDO_MEMBER];
   const Definition* vector = find(float3_type, OP_TYPE_VECTOR, 3);
   const Definition* scalar = vector ? find(vector->instruction.operands[1], OP_TYPE_FLOAT, 2) : nullptr;
   if (!scalar || vector->instruction.operands[2] != 3 || scalar->instruction.operands[1] != 32 || members[SPECULAR_MEMBER] != float3_type)
      return std::nullopt;

   // Another pointer to the albedo has the type and the index. It has its last value where the output's vector is made.
   const Instruction* albedo = nullptr;
   bool is_written = false;
   for (const Instruction& chain : chains)
   {
      if (chain.operands[2] != inputs || chain.operands.size() < 4 || !is_constant(chain.operands[3], ALBEDO_MEMBER))
         continue;
      if (chain.operands.size() == 4)
         albedo = &chain;
      for (const Instruction& store : stores)
      {
         if (store.operands[0] != chain.operands[1])
            continue;
         if (store.begin > output.begin)
            return std::nullopt;
         is_written = true;
      }
   }
   if (!albedo || !is_written)
      return std::nullopt;

   uint32_t bound = words[BOUND_WORD];
   const uint32_t scalar_type = scalar->instruction.operands[0];
   std::vector<uint32_t> patched(words.begin(), words.begin() + output.begin);
   patched.reserve(words.size() + 32);
   const uint32_t address = bound++, value = bound++, root = bound++;
   Append(patched, OP_ACCESS_CHAIN, {albedo->operands[0], address, inputs, albedo->operands[3]});
   Append(patched, OP_LOAD, {float3_type, value, address});
   Append(patched, OP_EXT_INST, {float3_type, root, extended, SQRT, value});
   std::array<uint32_t, 3> rgb;
   for (uint32_t i = 0; i < rgb.size(); i++)
   {
      rgb[i] = bound++;
      Append(patched, OP_COMPOSITE_EXTRACT, {scalar_type, rgb[i], root, i});
   }
   Append(patched, OP_COMPOSITE_CONSTRUCT, {output.operands[0], output.operands[1], rgb[0], rgb[1], rgb[2], output.operands[5]});
   patched.insert(patched.end(), words.begin() + output.GetEnd(), words.end());
   patched[BOUND_WORD] = bound;
   return patched;
}
} // namespace Youngblood
