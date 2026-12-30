#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Shaders/ShaderSpirvInstructions.hpp"

// What RayJitterPatch.hpp, RayHitPatch.hpp and GlassPatch.hpp share to change the game's ray tracing shaders: the switch that tells which changes are on,
// and reading and writing the SPIR-V.
namespace Youngblood {
constexpr std::array<uint32_t, 2> RAY_SHADERS = {0xA36503BF, 0xAFCFDDD3}; // Of the opaque surfaces and of the glass

enum RayChange : uint32_t // Bits
{
   RAY_CHANGE_JITTER = 1,
   RAY_CHANGE_OFFSET = 2,
   RAY_CHANGE_LIGHTS = 4,
   RAY_CHANGE_AMBIENT = 8,
   RAY_CHANGE_LOBE = 16,
   RAY_CHANGE_VIEW = 32,
   RAY_CHANGE_NOISE = 64,
   RAY_CHANGE_GLASS = 128,
   RAY_CHANGES_END = 256,
};

// The switch: a fraction of "rt_glossyReflectionsBlurRadius" that nobody sets, the bits / 4096. The shaders have that variable in a constant that they don't
// read. To the composite, whose blur has it as a radius, it's 0.06 pixels at most.
constexpr float RAY_MARK_STEP = 1.f / 4096.f;
constexpr float RAY_MARK_TOLERANCE = 1.f / 256.f; // In steps. The marks are exact, a radius like 50.04 isn't one: 163.84 steps.

// The player's own radius without a change, else the nearest whole one with the mark
inline float MarkRays(float blur_radius, uint32_t changes)
{
   return changes != 0 ? std::round(blur_radius) + float(changes) * RAY_MARK_STEP : blur_radius;
}

namespace Rays {
constexpr uint32_t OP_FUNCTION_CALL = 57, OP_IMAGE_SAMPLE_LOD = 88, OP_IMAGE_FETCH = 95, OP_IMAGE = 100, OP_CONVERT_F_TO_U = 109, OP_CONVERT_F_TO_S = 110, OP_CONVERT_U_TO_F = 112;
constexpr uint32_t OP_F_NEGATE = 127, OP_I_ADD = 128, OP_I_SUB = 130, OP_I_MUL = 132, OP_VECTOR_TIMES_SCALAR = 142, OP_DOT = 148;
constexpr uint32_t OP_LOGICAL_OR = 166, OP_LOGICAL_AND = 167, OP_LOGICAL_NOT = 168, OP_SELECT = 169, OP_I_EQUAL = 170, OP_I_NOT_EQUAL = 171, OP_U_LESS_THAN = 176, OP_F_ORD_EQUAL = 180, OP_F_ORD_LESS_THAN = 184;
constexpr uint32_t OP_SHIFT_RIGHT = 194, OP_SHIFT_LEFT = 196, OP_BITWISE_OR = 197, OP_BITWISE_XOR = 198, OP_BITWISE_AND = 199;
constexpr uint32_t OP_LOOP_MERGE = 246, OP_SELECTION_MERGE = 247, OP_LABEL = 248, OP_BRANCH = 249, OP_BRANCH_CONDITIONAL = 250;
constexpr uint32_t FABS = 4, FRACT = 10, SQRT = 31, INVERSE_SQRT = 32, FMIN = 37, UMIN = 38, FMAX = 40, FCLAMP = 43, FMIX = 46, PACK_HALF_2X16 = 58, UNPACK_HALF_2X16 = 62, NORMALIZE = 69; // Of GLSL.std.450
constexpr uint32_t STORAGE_UNIFORM = 2, STORAGE_FUNCTION = 7, WORLD_RAY_DIRECTION = 5322, FRAGMENT_POSITION = 15;
constexpr uint32_t FRAME_ROW = 6, REFLECTIONS_ROW = 19; // Of the view's constants. The latter's y is the blur's radius.

struct Module
{
   struct Sum
   {
      Luma::Shaders::Spirv::Instruction instruction;
      size_t variables = 0; // Where its function's variables begin
   };

   std::unordered_map<uint32_t, Luma::Shaders::Spirv::Instruction> definitions; // By id, of what has a type and a result
   std::vector<Luma::Shaders::Spirv::Instruction> code; // All of the functions
   std::vector<Luma::Shaders::Spirv::Instruction> stores;
   std::vector<Sum> sums;
   uint32_t extended = 0, int_type = 0, uint_type = 0, float_type = 0, float2_type = 0, float3_type = 0, int2_type = 0, bool_type = 0, float2_pointer = 0, ray_direction = 0, fragment_position = 0;
   size_t first_function = 0;

   // The operands after the type and the result, empty for another instruction
   std::span<const uint32_t> Find(uint32_t id, uint32_t op, size_t count) const
   {
      const auto it = definitions.find(id);
      return it != definitions.end() && it->second.op == op && it->second.operands.size() == 2 + count ? it->second.operands.subspan(2) : std::span<const uint32_t>();
   }

   // Of what an operand of another one is. Empty when that one wasn't found either.
   std::span<const uint32_t> Find(std::span<const uint32_t> user, size_t operand, uint32_t op, size_t count) const { return !user.empty() ? Find(user[operand], op, count) : user; }

   bool IsConstant(uint32_t id, uint32_t value) const
   {
      const std::span<const uint32_t> constant = Find(id, Luma::Shaders::Spirv::OP_CONSTANT, 1);
      return !constant.empty() && constant[0] == value;
   }

   bool IsNumber(uint32_t id, float value) const { return IsConstant(id, std::bit_cast<uint32_t>(value)); }

   // To a float of a uniform buffer
   bool IsFloatPointer(uint32_t type) const
   {
      const auto pointer = definitions.find(type);
      return pointer != definitions.end() && pointer->second.op == Luma::Shaders::Spirv::OP_TYPE_POINTER && pointer->second.operands[1] == STORAGE_UNIFORM && pointer->second.operands[2] == float_type;
   }

   // The address of another number in the row that has the mark, for the view's constants. Null if the shader doesn't read it.
   const Luma::Shaders::Spirv::Instruction* FindReflectionsRow(uint32_t component) const
   {
      const auto found = std::ranges::find_if(code, [&](const Luma::Shaders::Spirv::Instruction& chain) {
         return chain.op == Luma::Shaders::Spirv::OP_ACCESS_CHAIN && chain.operands.size() == 5 && IsConstant(chain.operands[3], REFLECTIONS_ROW) && IsConstant(chain.operands[4], component) && IsFloatPointer(chain.operands[0]);
      });
      return found != code.end() ? &*found : nullptr;
   }
};

// None for a shader that isn't one of `hashes`, or without a type that the changes need
inline std::optional<Module> Read(std::span<const uint32_t> words, uint32_t hash, std::span<const uint32_t> hashes = RAY_SHADERS)
{
   using namespace Luma::Shaders::Spirv;
   if (words.size() <= HEADER_WORDS || !std::ranges::contains(hashes, hash))
      return std::nullopt;
   Module module;
   size_t variables = 0; // After the first label of the function
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         return std::nullopt;
      at = instruction->GetEnd();
      const std::span<const uint32_t> operands = instruction->operands;
      if (module.first_function != 0)
      {
         module.code.push_back(*instruction);
      }
      switch (instruction->op)
      {
      case OP_EXT_INST_IMPORT:
         if (operands.size() > 1 && GetString(operands.subspan(1)) == "GLSL.std.450")
            module.extended = operands[0];
         break;
      case OP_DECORATE:
         if (operands.size() == 3 && operands[1] == BUILT_IN && operands[2] == WORLD_RAY_DIRECTION)
            module.ray_direction = operands[0];
         if (operands.size() == 3 && operands[1] == BUILT_IN && operands[2] == FRAGMENT_POSITION)
            module.fragment_position = operands[0];
         break;
      case OP_TYPE_BOOL: module.bool_type = operands[0]; break;
      case OP_TYPE_INT:
         if (operands.size() == 3 && operands[1] == 32)
         {
            if (operands[2] != 0)
               module.int_type = operands[0];
            else
               module.uint_type = operands[0];
         }
         break;
      case OP_TYPE_FLOAT:
         if (operands.size() == 2 && operands[1] == 32)
            module.float_type = operands[0];
         break;
      case OP_TYPE_VECTOR:
         if (operands.size() == 3 && operands[1] == module.float_type && operands[2] == 2)
            module.float2_type = operands[0];
         if (operands.size() == 3 && operands[1] == module.float_type && operands[2] == 3)
            module.float3_type = operands[0];
         if (operands.size() == 3 && operands[1] == module.int_type && operands[2] == 2)
            module.int2_type = operands[0];
         break;
      case OP_TYPE_SAMPLED_IMAGE: module.definitions[operands[0]] = *instruction; break;
      case OP_TYPE_POINTER:
         if (operands.size() == 3 && operands[1] == STORAGE_FUNCTION && operands[2] == module.float2_type)
            module.float2_pointer = operands[0];
         module.definitions[operands[0]] = *instruction;
         break;
      case OP_FUNCTION:
         module.first_function = module.first_function != 0 ? module.first_function : instruction->begin;
         variables = 0;
         break;
      case OP_LABEL: variables = variables != 0 ? variables : at; break;
      case OP_STORE: module.stores.push_back(*instruction); break;
      case OP_SELECT:
      case OP_CONSTANT:
      case OP_LOAD:
      case OP_ACCESS_CHAIN:
      case OP_COMPOSITE_CONSTRUCT:
      case OP_VECTOR_SHUFFLE:
      case OP_CONVERT_F_TO_S:
      case OP_CONVERT_U_TO_F:
      case OP_I_ADD:
      case OP_I_MUL:
      case OP_IMAGE_SAMPLE_LOD:
      case OP_BITWISE_AND:
      case OP_I_EQUAL:
      case OP_F_MUL:
      case OP_F_ADD:
      case OP_F_SUB:
      case OP_F_DIV:
      case OP_EXT_INST:
      case OP_FUNCTION_CALL:
      case OP_VECTOR_TIMES_SCALAR:
      case OP_DOT:
      case OP_LOGICAL_OR:
      case OP_I_NOT_EQUAL:
      case OP_U_LESS_THAN:
      case OP_F_ORD_EQUAL:
         if (operands.size() < 3)
            return std::nullopt;
         module.definitions[operands[1]] = *instruction;
         if (instruction->op == OP_F_ADD)
            module.sums.push_back({.instruction = *instruction, .variables = variables});
         break;
      default: break;
      }
   }
   if (module.extended == 0 || module.int_type == 0 || module.uint_type == 0 || module.float_type == 0 || module.bool_type == 0 || module.first_function == 0)
      return std::nullopt;
   return module;
}

// The changed module: a copy of the game's up to a place that moves on, with instructions of its own in between
class Patch
{
public:
   // The constants and types come first, before the first function
   Patch(std::span<const uint32_t> source, const Module& module)
       : source(source), module(module), bound(source[Luma::Shaders::Spirv::BOUND_WORD])
   {
      words.reserve(source.size() + 1024);
      CopyTo(module.first_function);
   }

   void CopyTo(size_t end)
   {
      words.insert(words.end(), source.begin() + at, source.begin() + end);
      at = end;
   }

   // Up to an instruction that isn't copied
   void CopyToAndSkip(const Luma::Shaders::Spirv::Instruction& instruction)
   {
      CopyTo(instruction.begin);
      at = instruction.GetEnd();
   }

   // The rest. Nothing after it.
   std::vector<uint32_t> Finish()
   {
      CopyTo(source.size());
      words[Luma::Shaders::Spirv::BOUND_WORD] = bound;
      return std::move(words);
   }

   // Without a result, or with one of the game's
   void Append(uint32_t op, std::initializer_list<uint32_t> operands) { Luma::Shaders::Spirv::Append(words, op, operands); }

   // These return the result's id
   uint32_t AddType(uint32_t op, std::initializer_list<uint32_t> operands)
   {
      Luma::Shaders::Spirv::Append(words, op, {bound}, std::span(operands.begin(), operands.size()));
      return bound++;
   }

   uint32_t Add(uint32_t op, uint32_t type, std::span<const uint32_t> operands)
   {
      Luma::Shaders::Spirv::Append(words, op, {type, bound}, operands);
      return bound++;
   }

   uint32_t Add(uint32_t op, uint32_t type, std::initializer_list<uint32_t> operands) { return Add(op, type, std::span(operands.begin(), operands.size())); }

   uint32_t AddConstant(uint32_t type, uint32_t value) { return Add(Luma::Shaders::Spirv::OP_CONSTANT, type, {value}); }

   uint32_t AddUint(uint32_t value) { return AddConstant(module.uint_type, value); }

   uint32_t AddFloat(float value) { return AddConstant(module.float_type, std::bit_cast<uint32_t>(value)); }

   uint32_t Float(uint32_t op, uint32_t a, uint32_t b) { return Add(op, module.float_type, {a, b}); }

   uint32_t Uint(uint32_t op, uint32_t a, uint32_t b) { return Add(op, module.uint_type, {a, b}); }

   uint32_t Bool(uint32_t op, uint32_t a, uint32_t b) { return Add(op, module.bool_type, {a, b}); }

   uint32_t Select(uint32_t condition, uint32_t a, uint32_t b) { return Add(OP_SELECT, module.float_type, {condition, a, b}); }

   uint32_t Extract(uint32_t vector, uint32_t index) { return Add(Luma::Shaders::Spirv::OP_COMPOSITE_EXTRACT, module.float_type, {vector, index}); }

   uint32_t Extended(uint32_t type, uint32_t function, std::initializer_list<uint32_t> operands)
   {
      Luma::Shaders::Spirv::Append(words, Luma::Shaders::Spirv::OP_EXT_INST, {type, bound, module.extended, function}, std::span(operands.begin(), operands.size()));
      return bound++;
   }

private:
   std::span<const uint32_t> source;
   const Module& module;
   size_t at = 0;
   std::vector<uint32_t> words;
   uint32_t bound;
};

// The constants of a change's test, before the first function
struct Mark
{
   uint32_t row = 0, component = 0, steps = 0, half = 0, tolerance = 0, end = 0, change = 0, zero = 0;
};

inline Mark AddMark(Patch* patch, const Module& module, RayChange change)
{
   return {.row = patch->AddConstant(module.int_type, REFLECTIONS_ROW),
      .component = patch->AddUint(1),
      .steps = patch->AddFloat(1.f / RAY_MARK_STEP),
      .half = patch->AddFloat(0.5f),
      .tolerance = patch->AddFloat(RAY_MARK_TOLERANCE),
      .end = patch->AddUint(RAY_CHANGES_END),
      .change = patch->AddUint(change),
      .zero = patch->AddUint(0)};
}

// Whether the change is on: a bool's id. The fraction has to be a whole number of steps, below all the bits' sum, with the change's bit. `address`: of any
// float in the view's constants.
inline uint32_t TestMark(Patch* patch, const Module& module, const Mark& mark, const Luma::Shaders::Spirv::Instruction& address)
{
   using namespace Luma::Shaders::Spirv;
   const uint32_t pointer = patch->Add(OP_ACCESS_CHAIN, address.operands[0], {address.operands[2], mark.row, mark.component});
   const uint32_t radius = patch->Add(OP_LOAD, module.float_type, {pointer});
   const uint32_t steps = patch->Float(OP_F_MUL, patch->Extended(module.float_type, FRACT, {radius}), mark.steps);
   const uint32_t bits = patch->Add(OP_CONVERT_F_TO_U, module.uint_type, {patch->Float(OP_F_ADD, steps, mark.half)});
   const uint32_t whole = patch->Add(OP_CONVERT_U_TO_F, module.float_type, {bits});
   const uint32_t distance = patch->Extended(module.float_type, FABS, {patch->Float(OP_F_SUB, steps, whole)});
   const uint32_t is_whole = patch->Bool(OP_F_ORD_LESS_THAN, distance, mark.tolerance);
   const uint32_t is_mark = patch->Bool(OP_U_LESS_THAN, bits, mark.end);
   const uint32_t has_bit = patch->Bool(OP_I_NOT_EQUAL, patch->Uint(OP_BITWISE_AND, bits, mark.change), mark.zero);
   return patch->Bool(OP_LOGICAL_AND, patch->Bool(OP_LOGICAL_AND, is_whole, is_mark), has_bit);
}
} // namespace Rays
} // namespace Youngblood
