#include "Shaders/ShaderOutputClampSpirv.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <unordered_map>
#include <utility>

#include "Shaders/ShaderSpirvInstructions.hpp"

namespace Luma {
namespace Shaders {
namespace Patching {
namespace {
using enum Spirv::Op;
using enum Spirv::Decoration;
using Spirv::Append;
using Spirv::BOUND_WORD;
using Spirv::HEADER_WORDS;
using Spirv::Instruction;

// Of GLSL.std.450. The N ones take the other operand over a NaN, as D3D's saturate.
enum Function : uint32_t
{
   FLOOR = 8,
   N_MAX = 80,
   N_CLAMP = 81,
};

constexpr std::array<uint32_t, 4> GLSL_NAME = {0x4C534C47, 0x6474732E, 0x3035342E, 0}; // "GLSL.std.450"

constexpr uint32_t FRAGMENT = 4, INPUT = 1, OUTPUT = 3;

struct Type
{
   uint32_t op = 0;
   std::span<const uint32_t> operands; // After the result id
};

struct EntryPoint
{
   uint32_t function = 0;
   std::span<const uint32_t> interface_ids; // The variables it uses
};

// 32 bit, for all of an output's components
struct Constants
{
   uint32_t zero = 0, one = 0, scale = 0, half = 0, inverse_scale = 0, largest = 0;
};

struct Output
{
   uint32_t variable = 0;
   uint32_t type = 0; // A float or a vector of them
   uint32_t wide = 0; // The same of 32 bits: a module that only stores halves can't calculate with them
   uint32_t count = 1;
   uint32_t component = 0; // The target's that its first one is
   uint32_t pointer = 0, index = 0; // To the first element, for an array over several targets
   Constants constants;
};

std::optional<std::vector<Instruction>> Split(std::span<const uint32_t> words)
{
   std::vector<Instruction> instructions;
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = Spirv::ReadInstruction(words, at);
      if (!instruction)
         return std::nullopt;
      instructions.push_back(*instruction);
      at = instruction->GetEnd();
   }
   return instructions;
}

// Written in place of the color
struct Replacement
{
   ReactiveMask mask = ReactiveMask::Alpha;
   std::optional<uint32_t> positions; // A motion vector: the location of this frame's, with last frame's after it
};

std::optional<std::vector<uint32_t>> RewriteOutput0(std::span<const uint32_t> words, OutputClamp clamp, uint32_t components, uint32_t locations, const std::optional<Replacement>& replacement)
{
   if (words.size() <= HEADER_WORDS)
      return std::nullopt;
   const std::optional<std::vector<Instruction>> instructions = Split(words);
   if (!instructions)
      return std::nullopt;

   std::unordered_map<uint32_t, Type> types;
   std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint32_t>> decorations;
   std::vector<EntryPoint> entry_points;
   std::vector<std::pair<uint32_t, uint32_t>> variables; // Outputs, with the pointer's type
   std::vector<uint32_t> inputs;
   uint32_t library = 0;
   size_t memory_model = 0, first_function = 0;
   for (const Instruction& instruction : *instructions)
   {
      const std::span<const uint32_t> operands = instruction.operands;
      if (instruction.op == OP_FUNCTION)
      {
         first_function = instruction.begin;
         break;
      }
      switch (instruction.op)
      {
      case OP_EXT_INST_IMPORT:
         if (operands.size() > 1 && std::ranges::equal(operands.subspan(1), GLSL_NAME))
            library = operands[0];
         break;
      case OP_MEMORY_MODEL: memory_model = instruction.begin; break;
      case OP_ENTRY_POINT:
         if (operands.size() >= 3 && operands[0] == FRAGMENT)
         {
            // The name ends in the first word with a zero byte
            const auto name_end = std::ranges::find_if(operands.subspan(2), [](uint32_t word) { return ((word - 0x01010101u) & ~word & 0x80808080u) != 0; });
            const size_t first = size_t(name_end - operands.subspan(2).begin()) + 3;
            entry_points.push_back({operands[1], first < operands.size() ? operands.subspan(first) : std::span<const uint32_t>()});
         }
         break;
      case OP_DECORATE:
         if (operands.size() >= 3)
            decorations[operands[0]][operands[1]] = operands[2];
         break;
      case OP_TYPE_INT:
      case OP_TYPE_FLOAT:
      case OP_TYPE_VECTOR:
      case OP_TYPE_ARRAY:
      case OP_TYPE_POINTER:
         if (operands.size() >= 2)
            types[operands[0]] = {instruction.op, operands.subspan(1)};
         break;
      case OP_VARIABLE:
         if (operands.size() >= 3 && operands[2] == OUTPUT)
            variables.push_back({operands[1], operands[0]});
         else if (operands.size() >= 3 && operands[2] == INPUT)
            inputs.push_back(operands[1]);
         break;
      default: break;
      }
   }
   if (entry_points.empty() || memory_model == 0 || first_function == 0)
      return std::nullopt;

   uint32_t bound = words[BOUND_WORD];
   const auto get_type = [&](uint32_t id, uint32_t op, size_t operands) -> const Type* {
      const auto it = types.find(id);
      return it != types.end() && it->second.op == op && it->second.operands.size() >= operands ? &it->second : nullptr;
   };
   std::vector<uint32_t> declarations; // Before the first function
   // The module's own, if it has it: it can't have two
   std::vector<std::pair<std::vector<uint32_t>, uint32_t>> added_types;
   const auto add_type = [&](uint32_t op, std::vector<uint32_t> operands) {
      for (const auto& [id, type] : types)
      {
         if (type.op == op && std::ranges::equal(type.operands, operands))
            return id;
      }
      operands.insert(operands.begin(), op);
      if (const auto added = std::ranges::find(added_types, operands, [](const auto& entry) -> const auto& { return entry.first; }); added != added_types.end())
         return added->second;
      const uint32_t id = bound++;
      Append(declarations, op, {id}, std::span(operands).subspan(1));
      added_types.push_back({std::move(operands), id});
      return id;
   };
   std::array<uint32_t, 2> positions = {};
   uint32_t scalar3 = 0;
   if (replacement && replacement->positions)
   {
      // The pixel shader reads an input that the game's vertex shader doesn't write
      if (std::ranges::any_of(inputs, [&](uint32_t input) { return decorations[input].contains(LOCATION) && decorations[input].at(LOCATION) >= *replacement->positions; }))
         return std::nullopt;
      scalar3 = add_type(OP_TYPE_VECTOR, {add_type(OP_TYPE_FLOAT, {32}), 3});
      const uint32_t pointer = add_type(OP_TYPE_POINTER, {INPUT, scalar3});
      for (uint32_t& position : positions)
      {
         position = bound++;
         Append(declarations, OP_VARIABLE, {pointer, position, INPUT});
      }
   }
   std::vector<Output> outputs;
   for (const auto& [variable, pointer_type] : variables)
   {
      const std::unordered_map<uint32_t, uint32_t>& decorated = decorations[variable];
      const auto get = [&](uint32_t decoration) { return decorated.contains(decoration) ? decorated.at(decoration) : 0; };
      const Type* pointer = get_type(pointer_type, OP_TYPE_POINTER, 2);
      if (!pointer || !decorated.contains(LOCATION) || get(LOCATION) >= 32 || !(locations & (1u << get(LOCATION))) || get(INDEX) != 0)
         continue;
      Output output = {.variable = variable, .type = pointer->operands[1], .component = get(COMPONENT)};
      const Type* array = get_type(output.type, OP_TYPE_ARRAY, 2);
      if (array)
         output.type = array->operands[0];
      const Type* vector = get_type(output.type, OP_TYPE_VECTOR, 2);
      uint32_t scalar_id = vector ? vector->operands[0] : output.type;
      output.count = vector ? vector->operands[1] : 1;
      const Type* scalar = get_type(scalar_id, OP_TYPE_FLOAT, 1);
      if (!scalar || scalar->operands.size() != 1 || (scalar->operands[0] != 32 && scalar->operands[0] != 16) || output.component + output.count > 4)
         continue;
      output.wide = output.type;
      if (scalar->operands[0] == 16)
      {
         scalar_id = add_type(OP_TYPE_FLOAT, {32});
         output.wide = output.count == 1 ? scalar_id : add_type(OP_TYPE_VECTOR, {scalar_id, output.count});
      }
      if (array)
      {
         const auto integer = std::ranges::find_if(types, [](const auto& entry) { return entry.second.op == OP_TYPE_INT && entry.second.operands[0] == 32; });
         if (integer == types.end())
            return std::nullopt; // The array's length has one
         output.index = bound++;
         Append(declarations, OP_CONSTANT, {integer->first, output.index, 0});
         output.pointer = add_type(OP_TYPE_POINTER, {OUTPUT, output.type});
      }
      const auto add_constant = [&](float value) {
         const uint32_t single = bound++;
         Append(declarations, OP_CONSTANT, {scalar_id, single, std::bit_cast<uint32_t>(value)});
         if (output.count == 1)
            return single;
         const uint32_t all = bound++;
         Append(declarations, OP_CONSTANT_COMPOSITE, {output.wide, all}, std::vector<uint32_t>(output.count, single));
         return all;
      };
      output.constants = {add_constant(0.f), add_constant(1.f), add_constant(255.f), add_constant(0.5f), add_constant(1.f / 255.f), add_constant(LARGEST_FLOAT11)};
      outputs.push_back(output);
   }

   const uint32_t used_library = library != 0 ? library : bound++;
   const uint32_t color_mask = components & (clamp == OutputClamp::BlendInput ? 0x7 : 0xF);
   const uint32_t alpha_mask = clamp == OutputClamp::BlendInput ? components & 0x8 : 0;
   // Reads the output back before a return of the entry point: its functions are done with it then
   const auto append_clamp = [&](std::vector<uint32_t>& code, const Output& output) {
      const uint32_t all = (1u << output.count) - 1;
      if (replacement && all != 0xF)
         return false; // It lacks the alpha to blend with
      const uint32_t color = (color_mask >> output.component) & all, alpha = (alpha_mask >> output.component) & all;
      if ((color | alpha) == 0)
         return false;
      const auto call = [&](uint32_t function, const std::vector<uint32_t>& arguments) {
         const uint32_t result = bound++;
         Append(code, OP_EXT_INST, {output.wide, result, used_library, function}, arguments);
         return result;
      };
      const auto calculate = [&](uint32_t op, uint32_t left, uint32_t right) {
         const uint32_t result = bound++;
         Append(code, op, {output.wide, result, left, right});
         return result;
      };
      uint32_t pointer = output.variable;
      if (output.pointer != 0)
      {
         pointer = bound++;
         Append(code, OP_ACCESS_CHAIN, {output.pointer, pointer, output.variable, output.index});
      }
      const auto convert = [&](uint32_t type, uint32_t value) {
         if (output.wide == output.type)
            return value;
         const uint32_t converted = bound++;
         Append(code, OP_F_CONVERT, {type, converted, value});
         return converted;
      };
      const uint32_t loaded = bound++;
      Append(code, OP_LOAD, {output.type, loaded, pointer});
      const uint32_t written = convert(output.wide, loaded);
      uint32_t result = written;
      if (replacement && replacement->positions)
      {
         const uint32_t scalar = add_type(OP_TYPE_FLOAT, {32});
         const auto extract = [&](uint32_t value, uint32_t component) {
            const uint32_t extracted = bound++;
            Append(code, OP_COMPOSITE_EXTRACT, {scalar, extracted, value, component});
            return extracted;
         };
         const auto combine = [&](uint32_t x, uint32_t y, uint32_t w) {
            const uint32_t combined = bound++;
            Append(code, OP_COMPOSITE_CONSTRUCT, {output.wide, combined, x, y, x, w});
            return combined;
         };
         std::array<uint32_t, 2> projected;
         for (size_t i = 0; i < positions.size(); i++)
         {
            const uint32_t position = bound++;
            Append(code, OP_LOAD, {scalar3, position, positions[i]});
            const uint32_t w = extract(position, 2);
            projected[i] = calculate(OP_F_DIV, combine(extract(position, 0), extract(position, 1), w), combine(w, w, w));
         }
         const uint32_t motion = calculate(OP_F_SUB, projected[1], projected[0]);
         // saturate(alpha * 5 - 2)
         const auto add_number = [&](float value) {
            const uint32_t number = bound++;
            Append(declarations, OP_CONSTANT, {scalar, number, std::bit_cast<uint32_t>(value)});
            return number;
         };
         const uint32_t opacity = extract(written, 3), scaled = bound++, moved = bound++, weight = bound++;
         Append(code, OP_F_MUL, {scalar, scaled, opacity, add_number(5.f)});
         Append(code, OP_F_ADD, {scalar, moved, scaled, add_number(-2.f)});
         Append(code, OP_EXT_INST, {scalar, weight, used_library, N_CLAMP, moved, add_number(0.f), add_number(1.f)});
         Append(code, OP_STORE, {pointer, convert(output.type, combine(extract(motion, 0), extract(motion, 1), weight))});
         return true;
      }
      if (replacement)
      {
         const auto repeat = [&](uint32_t component) {
            const uint32_t repeated = bound++;
            Append(code, OP_VECTOR_SHUFFLE, {output.wide, repeated, written, written, component, component, component, component});
            return repeated;
         };
         const uint32_t opacity = repeat(3);
         uint32_t reactivity = opacity;
         if (replacement->mask != ReactiveMask::Alpha)
         {
            // The strongest channel, tonemapped so that HDR stays within 0-1
            const uint32_t strongest = call(N_MAX, {call(N_MAX, {call(N_MAX, {repeat(0), repeat(1)}), repeat(2)}), output.constants.zero});
            reactivity = calculate(OP_F_DIV, strongest, calculate(OP_F_ADD, strongest, output.constants.one));
            if (replacement->mask == ReactiveMask::Additive)
               reactivity = calculate(OP_F_MUL, reactivity, opacity);
            else if (replacement->mask == ReactiveMask::Premultiplied)
               reactivity = call(N_MAX, {reactivity, opacity});
         }
         result = call(N_CLAMP, {reactivity, output.constants.zero, output.constants.one});
         if (replacement->mask != ReactiveMask::Alpha)
         {
            const uint32_t second = replacement->mask == ReactiveMask::Premultiplied ? call(N_CLAMP, {opacity, output.constants.zero, output.constants.one}) : output.constants.zero;
            const uint32_t both = bound++;
            Append(code, OP_VECTOR_SHUFFLE, {output.wide, both, result, second, 0, 4, 4, 4});
            result = both;
         }
         Append(code, OP_STORE, {pointer, convert(output.type, result)});
         return true;
      }
      const auto take = [&](uint32_t mask, uint32_t clamped) {
         if (mask == all)
         {
            result = clamped;
            return;
         }
         const uint32_t mixed = bound++;
         std::vector<uint32_t> picked;
         for (uint32_t i = 0; i < output.count; i++)
            picked.push_back(mask & (1u << i) ? output.count + i : i);
         Append(code, OP_VECTOR_SHUFFLE, {output.wide, mixed, result, clamped}, picked);
         result = mixed;
      };
      const Constants& constants = output.constants;
      if (color != 0)
      {
         uint32_t clamped = clamp == OutputClamp::BlendInput ? call(N_MAX, {written, constants.zero})
                                                             : call(N_CLAMP, {written, constants.zero, clamp == OutputClamp::Floor ? constants.largest : constants.one});
         // UNORM's round to nearest
         if (clamp == OutputClamp::Unorm8)
            clamped = calculate(OP_F_MUL, call(FLOOR, {calculate(OP_F_ADD, calculate(OP_F_MUL, clamped, constants.scale), constants.half)}), constants.inverse_scale);
         take(color, clamped);
      }
      if (alpha != 0)
         take(alpha, call(N_CLAMP, {written, constants.zero, constants.one}));
      result = convert(output.type, result);
      Append(code, OP_STORE, {pointer, result});
      return true;
   };

   std::vector<uint32_t> patched(words.begin(), words.begin() + HEADER_WORDS);
   // The declarations grow with the code, which comes after them
   std::vector<uint32_t> functions;
   bool changed = false, annotated = false;
   const EntryPoint* entry_point = nullptr;
   for (const Instruction& instruction : *instructions)
   {
      if (instruction.begin == memory_model && library == 0)
         Append(patched, OP_EXT_INST_IMPORT, {used_library}, GLSL_NAME);
      if (!annotated && instruction.op >= OP_TYPE_VOID && instruction.op <= OP_VARIABLE)
      {
         annotated = true;
         for (uint32_t i = 0; positions[0] != 0 && i < positions.size(); i++)
            Append(patched, OP_DECORATE, {positions[i], LOCATION, *replacement->positions + i});
      }
      if (instruction.op == OP_FUNCTION && instruction.operands.size() >= 2)
      {
         const auto found = std::ranges::find(entry_points, instruction.operands[1], &EntryPoint::function);
         entry_point = found != entry_points.end() ? &*found : nullptr;
      }
      else if (instruction.op == OP_FUNCTION_END)
         entry_point = nullptr;
      else if (instruction.op == OP_RETURN && entry_point)
      {
         for (const Output& output : outputs)
         {
            if (std::ranges::contains(entry_point->interface_ids, output.variable))
               changed |= append_clamp(functions, output);
         }
      }
      std::vector<uint32_t>& target = instruction.begin >= first_function ? functions : patched;
      if (instruction.op == OP_ENTRY_POINT && positions[0] != 0 && instruction.operands[0] == FRAGMENT)
         Append(target, OP_ENTRY_POINT, {}, [&] {
            std::vector<uint32_t> operands(instruction.operands.begin(), instruction.operands.end());
            operands.insert(operands.end(), positions.begin(), positions.end());
            return operands; }());
      else
         target.insert(target.end(), words.begin() + instruction.begin, words.begin() + instruction.GetEnd());
   }
   if (!changed)
      return std::nullopt;
   patched.insert(patched.end(), declarations.begin(), declarations.end());
   patched.insert(patched.end(), functions.begin(), functions.end());
   patched[BOUND_WORD] = bound;
   return patched;
}
} // namespace

std::optional<std::vector<uint32_t>> ClampSpirvOutput0(std::span<const uint32_t> words, OutputClamp clamp, uint32_t components, uint32_t locations)
{
   return RewriteOutput0(words, clamp, components, locations, std::nullopt);
}

std::optional<std::vector<uint32_t>> WriteSpirvReactiveMask(std::span<const uint32_t> words, ReactiveMask mask)
{
   return RewriteOutput0(words, OutputClamp::Saturate, 0xF, 1, Replacement{.mask = mask});
}

std::optional<std::vector<uint32_t>> WriteSpirvBlendedMotionVector(std::span<const uint32_t> words, uint32_t location)
{
   return RewriteOutput0(words, OutputClamp::Saturate, 0xF, 1, Replacement{.positions = location});
}
} // namespace Patching
} // namespace Shaders
} // namespace Luma
