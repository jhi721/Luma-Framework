#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "Shaders/ShaderSpirvInstructions.hpp"
#include "TaaInputs.hpp"

// The reflections' rays through the point of the pixel that the frame's jitter samples, for DLSS Ray Reconstruction. The game's own start a quarter of a
// pixel to either side of the middle in turn, whatever the jitter, which its TAA makes nothing of.
namespace Youngblood {
constexpr std::array<uint32_t, 2> RAY_SHADERS = {0xA36503BF, 0xAFCFDDD3}; // Of the opaque surfaces and of the glass

constexpr uint32_t RAY_JITTER_PHASES = 32; // How many the engine has to have while the rays follow them

// The switch: a fraction of "rt_glossyReflectionsBlurRadius" that nobody sets. The shaders have that variable in a constant that they don't read.
// The game's blur of the reflections isn't drawn then, and to what else reads it this is a small part of a pixel.
constexpr float RAY_JITTER_MARK = 97.f / 128.f;

inline float MarkRayJitter(float blur_radius)
{
   return std::floor(blur_radius) + RAY_JITTER_MARK;
}

// None for another shader, or one that isn't as expected. "x = (id + 0.5) + offset", where offset is (phase & 1 ? -0.25 : 0.25) with TAA, becomes
// "x = (id + 0.5) + (marked ? -jitter[phase & 31] : offset)". The engine counts the phases and the constant with the frame's number together.
inline std::optional<std::vector<uint32_t>> PatchRayJitter(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   constexpr uint32_t OP_CONVERT_F_TO_S = 110, OP_SELECT = 169, OP_I_EQUAL = 170, OP_F_ORD_LESS_THAN = 184, OP_BITWISE_AND = 199, OP_LABEL = 248;
   constexpr uint32_t FABS = 4, FRACT = 10; // Of GLSL.std.450
   constexpr uint32_t STORAGE_UNIFORM = 2, STORAGE_FUNCTION = 7;
   constexpr uint32_t FRAME_ROW = 6, REFLECTIONS_ROW = 19; // The latter's y is the blur's radius
   constexpr float GAME_OFFSET = 0.25f;

   struct Sum
   {
      Instruction instruction;
      size_t variables = 0; // Where its function's begin
   };

   if (words.size() <= HEADER_WORDS || !std::ranges::contains(RAY_SHADERS, hash))
      return std::nullopt;
   std::unordered_map<uint32_t, Instruction> definitions; // By id, of what has a type and a result
   std::vector<Instruction> selects, stores;
   std::vector<Sum> sums;
   uint32_t extended = 0, int_type = 0, uint_type = 0, float_type = 0, float2_type = 0, bool_type = 0, float2_pointer = 0;
   size_t first_function = 0, variables = 0; // The latter: after the first label of the function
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
      case OP_TYPE_BOOL: bool_type = operands[0]; break;
      case OP_TYPE_INT:
         if (operands.size() == 3 && operands[1] == 32)
            (operands[2] != 0 ? int_type : uint_type) = operands[0];
         break;
      case OP_TYPE_FLOAT:
         if (operands.size() == 2 && operands[1] == 32)
            float_type = operands[0];
         break;
      case OP_TYPE_VECTOR:
         if (operands.size() == 3 && operands[1] == float_type && operands[2] == 2)
            float2_type = operands[0];
         break;
      case OP_TYPE_POINTER:
         if (operands.size() == 3 && operands[1] == STORAGE_FUNCTION && operands[2] == float2_type)
            float2_pointer = operands[0];
         definitions[operands[0]] = *instruction;
         break;
      case OP_FUNCTION:
         first_function = first_function != 0 ? first_function : instruction->begin;
         variables = 0;
         break;
      case OP_LABEL: variables = variables != 0 ? variables : at; break;
      case OP_STORE: stores.push_back(*instruction); break;
      case OP_SELECT: selects.push_back(*instruction); [[fallthrough]];
      case OP_CONSTANT:
      case OP_LOAD:
      case OP_ACCESS_CHAIN:
      case OP_COMPOSITE_CONSTRUCT:
      case OP_CONVERT_F_TO_S:
      case OP_BITWISE_AND:
      case OP_I_EQUAL:
      case OP_F_MUL:
      case OP_F_ADD:
         if (operands.size() < 3)
            return std::nullopt;
         definitions[operands[1]] = *instruction;
         if (instruction->op == OP_F_ADD && operands[0] == float2_type)
            sums.push_back({.instruction = *instruction, .variables = variables});
         break;
      default: break;
      }
   }
   if (extended == 0 || int_type == 0 || uint_type == 0 || float_type == 0 || float2_type == 0 || bool_type == 0 || float2_pointer == 0)
      return std::nullopt;

   // The operands after the type and the result, empty for another instruction
   const auto find = [&definitions](uint32_t id, uint32_t op, size_t count) -> std::span<const uint32_t> {
      const auto it = definitions.find(id);
      return it != definitions.end() && it->second.op == op && it->second.operands.size() == 2 + count ? it->second.operands.subspan(2) : std::span<const uint32_t>();
   };
   const auto is_constant = [&find](uint32_t id, uint32_t value) {
      const std::span<const uint32_t> constant = find(id, OP_CONSTANT, 1);
      return !constant.empty() && constant[0] == value;
   };

   // The two offsets
   const Instruction* offset = nullptr;
   for (const Instruction& select : selects)
   {
      if (select.operands.size() != 5 || !is_constant(select.operands[3], std::bit_cast<uint32_t>(GAME_OFFSET)) || !is_constant(select.operands[4], std::bit_cast<uint32_t>(-GAME_OFFSET)))
         continue;
      if (offset)
         return std::nullopt;
      offset = &select;
   }
   if (!offset)
      return std::nullopt;

   // Of the frame's number, whose block has the reflections' constant too
   const std::span<const uint32_t> is_even = find(offset->operands[2], OP_I_EQUAL, 2);
   const std::span<const uint32_t> parity = !is_even.empty() && is_constant(is_even[1], 0) ? find(is_even[0], OP_BITWISE_AND, 2) : std::span<const uint32_t>();
   const std::span<const uint32_t> frame = !parity.empty() && is_constant(parity[1], 1) ? find(parity[0], OP_CONVERT_F_TO_S, 1) : std::span<const uint32_t>();
   const std::span<const uint32_t> number = !frame.empty() ? find(frame[0], OP_LOAD, 1) : std::span<const uint32_t>();
   const std::span<const uint32_t> address = !number.empty() ? find(number[0], OP_ACCESS_CHAIN, 3) : std::span<const uint32_t>();
   if (address.empty() || !is_constant(address[1], FRAME_ROW) || !is_constant(address[2], 0) || definitions.at(parity[0]).operands[0] != int_type)
      return std::nullopt;
   const uint32_t float_pointer = definitions.at(number[0]).operands[0];
   const auto pointer = definitions.find(float_pointer);
   if (pointer == definitions.end() || pointer->second.op != OP_TYPE_POINTER || pointer->second.operands[1] != STORAGE_UNIFORM || pointer->second.operands[2] != float_type)
      return std::nullopt;

   // Through a variable, times whether the TAA is on, into both components
   const auto stored = std::ranges::find_if(stores, [&](const Instruction& store) { return store.operands.size() == 2 && store.operands[1] == offset->operands[1]; });
   if (stored == stores.end())
      return std::nullopt;
   const Sum* found = nullptr;
   uint32_t game_offset = 0;
   for (const Sum& candidate : sums)
   {
      const std::span<const uint32_t> operands = candidate.instruction.operands;
      const std::span<const uint32_t> both = operands.size() == 4 ? find(operands[3], OP_COMPOSITE_CONSTRUCT, 2) : std::span<const uint32_t>();
      const std::span<const uint32_t> product = !both.empty() && both[0] == both[1] ? find(both[0], OP_F_MUL, 2) : std::span<const uint32_t>();
      const std::span<const uint32_t> loaded = !product.empty() ? find(product[0], OP_LOAD, 1) : std::span<const uint32_t>();
      if (loaded.empty() || loaded[0] != stored->operands[0])
         continue;
      if (found)
         return std::nullopt;
      found = &candidate;
      game_offset = both[0];
   }
   if (!found || found->variables == 0 || found->instruction.begin < offset->begin)
      return std::nullopt;
   const Instruction& sum = found->instruction;

   uint32_t bound = words[BOUND_WORD];
   std::vector<uint32_t> patched(words.begin(), words.begin() + first_function);
   patched.reserve(words.size() + 1024);
   const auto add_constant = [&](uint32_t type, uint32_t value) {
      Append(patched, OP_CONSTANT, {type, bound, value});
      return bound++;
   };
   const uint32_t reflections_row = add_constant(int_type, REFLECTIONS_ROW), radius_component = add_constant(uint_type, 1);
   const uint32_t last_phase = add_constant(int_type, RAY_JITTER_PHASES - 1), phase_count = add_constant(uint_type, RAY_JITTER_PHASES);
   const uint32_t mark = add_constant(float_type, std::bit_cast<uint32_t>(RAY_JITTER_MARK)), tolerance = add_constant(float_type, std::bit_cast<uint32_t>(1.f / 1024.f));
   std::array<uint32_t, RAY_JITTER_PHASES> offsets;
   for (uint32_t phase = 0; phase < RAY_JITTER_PHASES; phase++)
   {
      // The image moved by the jitter: what is in the middle of a pixel now was this far from it
      const float2 jitter = GetJitter(phase);
      const uint32_t x = add_constant(float_type, std::bit_cast<uint32_t>(-jitter.x)), y = add_constant(float_type, std::bit_cast<uint32_t>(-jitter.y));
      offsets[phase] = bound++;
      Append(patched, OP_CONSTANT_COMPOSITE, {float2_type, offsets[phase], x, y});
   }
   const uint32_t table_type = bound++, table_pointer = bound++, table = bound++, variable = bound++;
   Append(patched, OP_TYPE_ARRAY, {table_type, float2_type, phase_count});
   Append(patched, OP_TYPE_POINTER, {table_pointer, STORAGE_FUNCTION, table_type});
   Append(patched, OP_CONSTANT_COMPOSITE, {table_type, table}, offsets);

   patched.insert(patched.end(), words.begin() + first_function, words.begin() + found->variables);
   Append(patched, OP_VARIABLE, {table_pointer, variable, STORAGE_FUNCTION, table});
   patched.insert(patched.end(), words.begin() + found->variables, words.begin() + sum.begin);

   const uint32_t radius_address = bound++, radius = bound++, fraction = bound++, difference = bound++, distance = bound++, is_marked = bound++;
   Append(patched, OP_ACCESS_CHAIN, {float_pointer, radius_address, address[0], reflections_row, radius_component});
   Append(patched, OP_LOAD, {float_type, radius, radius_address});
   Append(patched, OP_EXT_INST, {float_type, fraction, extended, FRACT, radius});
   Append(patched, OP_F_SUB, {float_type, difference, fraction, mark});
   Append(patched, OP_EXT_INST, {float_type, distance, extended, FABS, difference});
   Append(patched, OP_F_ORD_LESS_THAN, {bool_type, is_marked, distance, tolerance});
   const uint32_t phase = bound++, jitter_address = bound++, jitter = bound++;
   Append(patched, OP_BITWISE_AND, {int_type, phase, parity[0], last_phase});
   Append(patched, OP_ACCESS_CHAIN, {float2_pointer, jitter_address, variable, phase});
   Append(patched, OP_LOAD, {float2_type, jitter, jitter_address});
   std::array<uint32_t, 2> xy;
   for (uint32_t i = 0; i < xy.size(); i++) // A vector's selection would need a vector of conditions
   {
      const uint32_t component = bound++;
      xy[i] = bound++;
      Append(patched, OP_COMPOSITE_EXTRACT, {float_type, component, jitter, i});
      Append(patched, OP_SELECT, {float_type, xy[i], is_marked, component, game_offset});
   }
   const uint32_t selected = bound++;
   Append(patched, OP_COMPOSITE_CONSTRUCT, {float2_type, selected, xy[0], xy[1]});
   Append(patched, OP_F_ADD, {sum.operands[0], sum.operands[1], sum.operands[2], selected});
   patched.insert(patched.end(), words.begin() + sum.GetEnd(), words.end());
   patched[BOUND_WORD] = bound;
   return patched;
}
} // namespace Youngblood
