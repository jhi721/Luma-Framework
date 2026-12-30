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

// What Luma changes in the rays of the reflections, each on its own:
// - Jitter: through the point of the pixel that the frame's jitter samples, for DLSS Ray Reconstruction. The game's own start a quarter of a pixel to either
//   side of the middle in turn, whatever the jitter, which its TAA makes nothing of.
// - Offset: closer to the surface. The game's start 7.5 cm above one that is 10 m away, and what touches it comes off in the reflection.
// - Lobe: nearly all of the directions that the material asks for, for DLSS Ray Reconstruction. The game leaves out the outer quarter against noise.
// - Noise: random numbers that are even over the pixels next to each other, for the game's own filter. The game's are white noise, which Ray Reconstruction wants.
// RayHitPatch.hpp has the changes of what they hit, GlassPatch.hpp those of the glass.
namespace Youngblood {
constexpr std::array<uint32_t, 2> RAY_SHADERS = {0xA36503BF, 0xAFCFDDD3}; // Of the opaque surfaces and of the glass

constexpr uint32_t RAY_JITTER_PHASES = 32; // How many the engine has to have while the rays follow them

// Along the normal, in meters: a constant and what each meter of view depth adds
constexpr float2 GAME_RAY_OFFSET = {0.005f, 0.007f};
constexpr float2 RAY_OFFSET = {0.001f, 0.0015f};

// What the first random number of a direction is multiplied by. Not 1: the last directions are at the horizon.
constexpr float GAME_RAY_LOBE = 0.75f, RAY_LOBE = 0.95f;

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
constexpr uint32_t OP_FUNCTION_CALL = 57, OP_CONVERT_F_TO_U = 109, OP_CONVERT_F_TO_S = 110, OP_CONVERT_U_TO_F = 112, OP_VECTOR_TIMES_SCALAR = 142, OP_DOT = 148;
constexpr uint32_t OP_LOGICAL_OR = 166, OP_LOGICAL_AND = 167, OP_SELECT = 169, OP_I_EQUAL = 170, OP_I_NOT_EQUAL = 171, OP_U_LESS_THAN = 176, OP_F_ORD_EQUAL = 180, OP_F_ORD_LESS_THAN = 184;
constexpr uint32_t OP_I_ADD = 128, OP_I_SUB = 130, OP_I_MUL = 132, OP_SHIFT_RIGHT = 194, OP_SHIFT_LEFT = 196, OP_BITWISE_OR = 197, OP_BITWISE_XOR = 198, OP_BITWISE_AND = 199, OP_LABEL = 248;
constexpr uint32_t OP_IMAGE_SAMPLE_LOD = 88;
constexpr uint32_t FABS = 4, FRACT = 10, SQRT = 31, FMIN = 37, FCLAMP = 43; // Of GLSL.std.450
constexpr uint32_t STORAGE_UNIFORM = 2, STORAGE_FUNCTION = 7, WORLD_RAY_DIRECTION = 5322, FRAGMENT_POSITION = 15;
constexpr uint32_t FRAME_ROW = 6, REFLECTIONS_ROW = 19; // Of the view's constants. The latter's y is the blur's radius.

struct Module
{
   struct Sum
   {
      Luma::Shaders::Spirv::Instruction instruction;
      size_t variables = 0; // Where its function's begin
   };

   std::unordered_map<uint32_t, Luma::Shaders::Spirv::Instruction> definitions; // By id, of what has a type and a result
   std::vector<Luma::Shaders::Spirv::Instruction> code; // All of the functions
   std::vector<Luma::Shaders::Spirv::Instruction> selects, stores, chains;
   std::vector<Sum> sums;
   uint32_t extended = 0, int_type = 0, uint_type = 0, float_type = 0, float2_type = 0, float3_type = 0, int2_type = 0, bool_type = 0, float2_pointer = 0, ray_direction = 0, fragment_position = 0;
   size_t first_function = 0;

   // The operands after the type and the result, empty for another instruction
   std::span<const uint32_t> Find(uint32_t id, uint32_t op, size_t count) const
   {
      const auto it = definitions.find(id);
      return it != definitions.end() && it->second.op == op && it->second.operands.size() == 2 + count ? it->second.operands.subspan(2) : std::span<const uint32_t>();
   }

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
      const auto found = std::ranges::find_if(chains, [&](const Luma::Shaders::Spirv::Instruction& chain) {
         return chain.operands.size() == 5 && IsConstant(chain.operands[3], REFLECTIONS_ROW) && IsConstant(chain.operands[4], component) && IsFloatPointer(chain.operands[0]);
      });
      return found != chains.end() ? &*found : nullptr;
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
            (operands[2] != 0 ? module.int_type : module.uint_type) = operands[0];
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
         if (instruction->op == OP_SELECT)
            module.selects.push_back(*instruction);
         else if (instruction->op == OP_ACCESS_CHAIN)
            module.chains.push_back(*instruction);
         else if (instruction->op == OP_F_ADD)
            module.sums.push_back({.instruction = *instruction, .variables = variables});
         break;
      default: break;
      }
   }
   if (module.extended == 0 || module.int_type == 0 || module.uint_type == 0 || module.float_type == 0 || module.bool_type == 0 || module.first_function == 0)
      return std::nullopt;
   return module;
}

// A module that gets ids of its own
struct Patch
{
   std::vector<uint32_t> words;
   uint32_t bound = 0;

   uint32_t AddConstant(uint32_t type, uint32_t value)
   {
      Luma::Shaders::Spirv::Append(words, Luma::Shaders::Spirv::OP_CONSTANT, {type, bound, value});
      return bound++;
   }
};

// The constants of a change's test, before the first function
struct Mark
{
   uint32_t row = 0, component = 0, steps = 0, half = 0, tolerance = 0, end = 0, change = 0, zero = 0;
};

inline Mark AddMark(Patch* patch, const Module& module, RayChange change)
{
   return {.row = patch->AddConstant(module.int_type, REFLECTIONS_ROW),
      .component = patch->AddConstant(module.uint_type, 1),
      .steps = patch->AddConstant(module.float_type, std::bit_cast<uint32_t>(1.f / RAY_MARK_STEP)),
      .half = patch->AddConstant(module.float_type, std::bit_cast<uint32_t>(0.5f)),
      .tolerance = patch->AddConstant(module.float_type, std::bit_cast<uint32_t>(RAY_MARK_TOLERANCE)),
      .end = patch->AddConstant(module.uint_type, RAY_CHANGES_END),
      .change = patch->AddConstant(module.uint_type, change),
      .zero = patch->AddConstant(module.uint_type, 0)};
}

// Whether the change is on: a bool's id. The fraction has to be a whole number of steps, below all the bits' sum, with the change's bit.
inline uint32_t TestMark(Patch* patch, const Module& module, const Mark& mark, uint32_t float_pointer, uint32_t view)
{
   using namespace Luma::Shaders::Spirv;
   const uint32_t address = patch->bound++, radius = patch->bound++, fraction = patch->bound++;
   Append(patch->words, OP_ACCESS_CHAIN, {float_pointer, address, view, mark.row, mark.component});
   Append(patch->words, OP_LOAD, {module.float_type, radius, address});
   Append(patch->words, OP_EXT_INST, {module.float_type, fraction, module.extended, FRACT, radius});
   const uint32_t steps = patch->bound++, above = patch->bound++, bits = patch->bound++, whole = patch->bound++, difference = patch->bound++, distance = patch->bound++;
   Append(patch->words, OP_F_MUL, {module.float_type, steps, fraction, mark.steps});
   Append(patch->words, OP_F_ADD, {module.float_type, above, steps, mark.half});
   Append(patch->words, OP_CONVERT_F_TO_U, {module.uint_type, bits, above});
   Append(patch->words, OP_CONVERT_U_TO_F, {module.float_type, whole, bits});
   Append(patch->words, OP_F_SUB, {module.float_type, difference, steps, whole});
   Append(patch->words, OP_EXT_INST, {module.float_type, distance, module.extended, FABS, difference});
   const uint32_t is_whole = patch->bound++, is_mark = patch->bound++, bit = patch->bound++, has_bit = patch->bound++, is_marked = patch->bound++, is_on = patch->bound++;
   Append(patch->words, OP_F_ORD_LESS_THAN, {module.bool_type, is_whole, distance, mark.tolerance});
   Append(patch->words, OP_U_LESS_THAN, {module.bool_type, is_mark, bits, mark.end});
   Append(patch->words, OP_BITWISE_AND, {module.uint_type, bit, bits, mark.change});
   Append(patch->words, OP_I_NOT_EQUAL, {module.bool_type, has_bit, bit, mark.zero});
   Append(patch->words, OP_LOGICAL_AND, {module.bool_type, is_marked, is_whole, is_mark});
   Append(patch->words, OP_LOGICAL_AND, {module.bool_type, is_on, is_marked, has_bit});
   return is_on;
}
} // namespace Rays

// None for another shader, or one that isn't as expected. "x = (id + 0.5) + offset", where offset is (phase & 1 ? -0.25 : 0.25) with TAA, becomes
// "x = (id + 0.5) + (marked ? -jitter[phase & 31] : offset)". The engine counts the phases and the constant with the frame's number together.
inline std::optional<std::vector<uint32_t>> PatchRayJitter(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   constexpr float GAME_OFFSET = 0.25f;
   const std::optional<Module> module = Read(words, hash);
   if (!module || module->float2_type == 0 || module->float2_pointer == 0)
      return std::nullopt;

   // The two offsets
   const Instruction* offset = nullptr;
   for (const Instruction& select : module->selects)
   {
      if (select.operands.size() != 5 || !module->IsConstant(select.operands[3], std::bit_cast<uint32_t>(GAME_OFFSET)) || !module->IsConstant(select.operands[4], std::bit_cast<uint32_t>(-GAME_OFFSET)))
         continue;
      if (offset)
         return std::nullopt;
      offset = &select;
   }
   if (!offset)
      return std::nullopt;

   // Of the frame's number, whose block has the reflections' constant too
   const std::span<const uint32_t> is_even = module->Find(offset->operands[2], OP_I_EQUAL, 2);
   const std::span<const uint32_t> parity = !is_even.empty() && module->IsConstant(is_even[1], 0) ? module->Find(is_even[0], OP_BITWISE_AND, 2) : std::span<const uint32_t>();
   const std::span<const uint32_t> frame = !parity.empty() && module->IsConstant(parity[1], 1) ? module->Find(parity[0], OP_CONVERT_F_TO_S, 1) : std::span<const uint32_t>();
   const std::span<const uint32_t> number = !frame.empty() ? module->Find(frame[0], OP_LOAD, 1) : std::span<const uint32_t>();
   const std::span<const uint32_t> address = !number.empty() ? module->Find(number[0], OP_ACCESS_CHAIN, 3) : std::span<const uint32_t>();
   if (address.empty() || !module->IsConstant(address[1], FRAME_ROW) || !module->IsConstant(address[2], 0) || module->definitions.at(parity[0]).operands[0] != module->int_type)
      return std::nullopt;
   const uint32_t float_pointer = module->definitions.at(number[0]).operands[0];
   if (!module->IsFloatPointer(float_pointer))
      return std::nullopt;

   // Through a variable, times whether the TAA is on, into both components
   const auto stored = std::ranges::find_if(module->stores, [&](const Instruction& store) { return store.operands.size() == 2 && store.operands[1] == offset->operands[1]; });
   if (stored == module->stores.end())
      return std::nullopt;
   const Module::Sum* found = nullptr;
   uint32_t game_offset = 0;
   for (const Module::Sum& candidate : module->sums)
   {
      const std::span<const uint32_t> operands = candidate.instruction.operands;
      const std::span<const uint32_t> both = operands.size() == 4 && operands[0] == module->float2_type ? module->Find(operands[3], OP_COMPOSITE_CONSTRUCT, 2) : std::span<const uint32_t>();
      const std::span<const uint32_t> product = !both.empty() && both[0] == both[1] ? module->Find(both[0], OP_F_MUL, 2) : std::span<const uint32_t>();
      const std::span<const uint32_t> loaded = !product.empty() ? module->Find(product[0], OP_LOAD, 1) : std::span<const uint32_t>();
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

   Patch patch = {.words = std::vector<uint32_t>(words.begin(), words.begin() + module->first_function), .bound = words[BOUND_WORD]};
   std::vector<uint32_t>& patched = patch.words;
   uint32_t& bound = patch.bound;
   patched.reserve(words.size() + 1024);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_JITTER);
   const uint32_t last_phase = patch.AddConstant(module->int_type, RAY_JITTER_PHASES - 1), phase_count = patch.AddConstant(module->uint_type, RAY_JITTER_PHASES);
   std::array<uint32_t, RAY_JITTER_PHASES> offsets;
   for (uint32_t phase = 0; phase < RAY_JITTER_PHASES; phase++)
   {
      // The image moved by the jitter: what is in the middle of a pixel now was this far from it
      const float2 jitter = GetJitter(phase);
      const uint32_t x = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(-jitter.x)), y = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(-jitter.y));
      offsets[phase] = bound++;
      Append(patched, OP_CONSTANT_COMPOSITE, {module->float2_type, offsets[phase], x, y});
   }
   const uint32_t table_type = bound++, table_pointer = bound++, table = bound++, variable = bound++;
   Append(patched, OP_TYPE_ARRAY, {table_type, module->float2_type, phase_count});
   Append(patched, OP_TYPE_POINTER, {table_pointer, STORAGE_FUNCTION, table_type});
   Append(patched, OP_CONSTANT_COMPOSITE, {table_type, table}, offsets);

   patched.insert(patched.end(), words.begin() + module->first_function, words.begin() + found->variables);
   Append(patched, OP_VARIABLE, {table_pointer, variable, STORAGE_FUNCTION, table});
   patched.insert(patched.end(), words.begin() + found->variables, words.begin() + sum.begin);

   const uint32_t is_marked = TestMark(&patch, *module, mark, float_pointer, address[0]);
   const uint32_t phase = bound++, jitter_address = bound++, jitter = bound++;
   Append(patched, OP_BITWISE_AND, {module->int_type, phase, parity[0], last_phase});
   Append(patched, OP_ACCESS_CHAIN, {module->float2_pointer, jitter_address, variable, phase});
   Append(patched, OP_LOAD, {module->float2_type, jitter, jitter_address});
   std::array<uint32_t, 2> xy;
   for (uint32_t i = 0; i < xy.size(); i++) // A vector's selection would need a vector of conditions
   {
      const uint32_t component = bound++;
      xy[i] = bound++;
      Append(patched, OP_COMPOSITE_EXTRACT, {module->float_type, component, jitter, i});
      Append(patched, OP_SELECT, {module->float_type, xy[i], is_marked, component, game_offset});
   }
   const uint32_t selected = bound++;
   Append(patched, OP_COMPOSITE_CONSTRUCT, {module->float2_type, selected, xy[0], xy[1]});
   Append(patched, OP_F_ADD, {sum.operands[0], sum.operands[1], sum.operands[2], selected});
   patched.insert(patched.end(), words.begin() + sum.GetEnd(), words.end());
   patched[BOUND_WORD] = bound;
   return patched;
}

// None as above. "position + normal * (0.005 + 0.007 * depth)" becomes "position + normal * ((marked ? 0.001 : 0.005) + (marked ? 0.0015 : 0.007) * depth)".
inline std::optional<std::vector<uint32_t>> PatchRayOffset(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   const std::optional<Module> module = Read(words, hash);
   if (!module)
      return std::nullopt;

   const Instruction *sum = nullptr, *product = nullptr;
   for (const Module::Sum& candidate : module->sums)
   {
      const std::span<const uint32_t> operands = candidate.instruction.operands;
      if (operands.size() != 4 || !module->IsConstant(operands[2], std::bit_cast<uint32_t>(GAME_RAY_OFFSET.x)))
         continue;
      const std::span<const uint32_t> factors = module->Find(operands[3], OP_F_MUL, 2);
      if (factors.empty() || !module->IsConstant(factors[0], std::bit_cast<uint32_t>(GAME_RAY_OFFSET.y)))
         continue;
      if (sum)
         return std::nullopt;
      sum = &candidate.instruction;
      product = &module->definitions.at(operands[3]);
   }
   if (!sum || sum->operands[0] != module->float_type || product->GetEnd() != sum->begin)
      return std::nullopt;

   // The view's constants, by the longest hit distance: next to the mark
   const Instruction* longest = module->FindReflectionsRow(3);
   if (!longest)
      return std::nullopt;

   Patch patch = {.words = std::vector<uint32_t>(words.begin(), words.begin() + module->first_function), .bound = words[BOUND_WORD]};
   patch.words.reserve(words.size() + 128);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_OFFSET);
   const uint32_t constant = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(RAY_OFFSET.x)), factor = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(RAY_OFFSET.y));
   patch.words.insert(patch.words.end(), words.begin() + module->first_function, words.begin() + product->begin);
   const uint32_t is_marked = TestMark(&patch, *module, mark, longest->operands[0], longest->operands[2]);
   const uint32_t selected_constant = patch.bound++, selected_factor = patch.bound++;
   Append(patch.words, OP_SELECT, {module->float_type, selected_constant, is_marked, constant, sum->operands[2]});
   Append(patch.words, OP_SELECT, {module->float_type, selected_factor, is_marked, factor, product->operands[2]});
   Append(patch.words, OP_F_MUL, {product->operands[0], product->operands[1], selected_factor, product->operands[3]});
   Append(patch.words, OP_F_ADD, {sum->operands[0], sum->operands[1], selected_constant, sum->operands[3]});
   patch.words.insert(patch.words.end(), words.begin() + sum->GetEnd(), words.end());
   patch.words[BOUND_WORD] = patch.bound;
   return patch.words;
}

// None as above, and for the glass, which has no lobe. "trim = 0.75" becomes "trim = marked ? 0.95 : 0.75".
inline std::optional<std::vector<uint32_t>> PatchRayLobe(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   const std::optional<Module> module = Read(words, hash, std::span(RAY_SHADERS).first(1));
   const Instruction* view = module ? module->FindReflectionsRow(3) : nullptr;
   if (!view)
      return std::nullopt;

   const Instruction* found = nullptr;
   for (const Instruction& store : module->stores)
   {
      if (store.operands.size() != 2 || !module->IsNumber(store.operands[1], GAME_RAY_LOBE))
         continue;
      if (found)
         return std::nullopt;
      found = &store;
   }
   if (!found)
      return std::nullopt;

   Patch patch = {.words = std::vector<uint32_t>(words.begin(), words.begin() + module->first_function), .bound = words[BOUND_WORD]};
   patch.words.reserve(words.size() + 128);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_LOBE);
   const uint32_t lobe = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(RAY_LOBE));
   patch.words.insert(patch.words.end(), words.begin() + module->first_function, words.begin() + found->begin);
   const uint32_t is_marked = TestMark(&patch, *module, mark, view->operands[0], view->operands[2]);
   const uint32_t selected = patch.bound++;
   Append(patch.words, OP_SELECT, {module->float_type, selected, is_marked, lobe, found->operands[1]});
   Append(patch.words, OP_STORE, {found->operands[0], selected});
   patch.words.insert(patch.words.end(), words.begin() + found->GetEnd(), words.end());
   patch.words[BOUND_WORD] = patch.bound;
   return patch.words;
}

// None as above, and for the glass, whose rays are a mirror's. The two random numbers of a ray become marked ? those of a sequence that is even over the pixels
// next to each other and over the frames : the game's white noise. It's R2 along a Hilbert curve, as in "XeGTAO.hlsl", in whole numbers.
inline std::optional<std::vector<uint32_t>> PatchRayNoise(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   constexpr uint32_t TILE = 512, RANDOM_BITS = 0xFFFFFF; // The game's
   constexpr float RANDOM_END = 16777216.f;
   constexpr uint32_t CURVE_LEVELS = 6, FRAME_STEP = 288, LAST_FRAME = 63; // A curve through 64x64 pixels, 64 frames
   constexpr std::array<uint32_t, 2> SEQUENCE = {3242174889, 2447445414}; // 0.7548776662 and 0.5698402909 of 2^32
   const std::optional<Module> module = Read(words, hash, std::span(RAY_SHADERS).first(1));
   const Instruction* view = module ? module->FindReflectionsRow(3) : nullptr;
   if (!view || module->float2_type == 0)
      return std::nullopt;

   // "(seed & 0xFFFFFF) / 2^24"
   const Instruction* found = nullptr;
   std::span<const uint32_t> seed;
   for (const Instruction& instruction : module->code)
   {
      if (instruction.op != OP_F_DIV || instruction.operands.size() != 4 || instruction.operands[0] != module->float2_type)
         continue;
      const std::span<const uint32_t> end = module->Find(instruction.operands[3], OP_COMPOSITE_CONSTRUCT, 2), number = module->Find(instruction.operands[2], OP_CONVERT_U_TO_F, 1);
      const std::span<const uint32_t> masked = !number.empty() ? module->Find(number[0], OP_BITWISE_AND, 2) : std::span<const uint32_t>();
      const std::span<const uint32_t> mask = !masked.empty() ? module->Find(masked[1], OP_COMPOSITE_CONSTRUCT, 2) : std::span<const uint32_t>();
      if (mask.empty() || end.empty() || !module->IsNumber(end[0], RANDOM_END) || !module->IsNumber(end[1], RANDOM_END) || !module->IsConstant(mask[0], RANDOM_BITS) || !module->IsConstant(mask[1], RANDOM_BITS))
         continue;
      if (found)
         return std::nullopt;
      found = &instruction;
      seed = module->Find(masked[0], OP_LOAD, 1);
   }
   if (!found || seed.empty())
      return std::nullopt;

   // Which begins as "(y * 512 + x, frame)"
   std::span<const uint32_t> start;
   for (const Instruction& store : module->stores)
   {
      if (store.operands.size() != 2 || store.operands[0] != seed[0])
         continue;
      if (!start.empty())
         return std::nullopt;
      start = module->Find(store.operands[1], OP_COMPOSITE_CONSTRUCT, 2);
   }
   const std::span<const uint32_t> tile = !start.empty() ? module->Find(start[0], OP_I_ADD, 2) : std::span<const uint32_t>();
   const std::span<const uint32_t> row = !tile.empty() ? module->Find(tile[0], OP_I_MUL, 2) : std::span<const uint32_t>();
   if (row.empty() || !module->IsConstant(row[1], TILE))
      return std::nullopt;

   Patch patch = {.words = std::vector<uint32_t>(words.begin(), words.begin() + module->first_function), .bound = words[BOUND_WORD]};
   patch.words.reserve(words.size() + 1024);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_NOISE);
   const auto constant = [&](uint32_t value) { return patch.AddConstant(module->uint_type, value); };
   const uint32_t zero = constant(0), one = constant(1), three = constant(3), eight = constant(8), last = constant((1 << CURVE_LEVELS) - 1), last_frame = constant(LAST_FRAME), frame_step = constant(FRAME_STEP), half = constant(1u << 31);
   const std::array<uint32_t, 2> factors = {constant(SEQUENCE[0]), constant(SEQUENCE[1])};
   const uint32_t scale = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(1.f / RANDOM_END));
   std::array<uint32_t, CURVE_LEVELS> levels, places;
   for (uint32_t level = 0; level < CURVE_LEVELS; level++)
   {
      levels[level] = constant(level);
      places[level] = constant(level * 2);
   }
   patch.words.insert(patch.words.end(), words.begin() + module->first_function, words.begin() + found->GetEnd());

   const auto add = [&](uint32_t op, uint32_t a, uint32_t b) {
      Append(patch.words, op, {module->uint_type, patch.bound, a, b});
      return patch.bound++;
   };
   uint32_t x = add(OP_BITWISE_AND, tile[1], last), y = add(OP_BITWISE_AND, row[0], last), index = zero;
   for (uint32_t level = CURVE_LEVELS; level-- > 0;)
   {
      const uint32_t right = add(OP_BITWISE_AND, add(OP_SHIFT_RIGHT, x, levels[level]), one), below = add(OP_BITWISE_AND, add(OP_SHIFT_RIGHT, y, levels[level]), one);
      index = add(OP_BITWISE_OR, index, add(OP_SHIFT_LEFT, add(OP_BITWISE_XOR, add(OP_I_MUL, right, three), below), places[level]));
      // In the upper half x and y change places, and in its right part both are mirrored first
      const uint32_t is_above = add(OP_I_SUB, below, one); // All bits
      const uint32_t mirror = add(OP_BITWISE_AND, add(OP_BITWISE_AND, add(OP_I_SUB, zero, right), is_above), last);
      x = add(OP_BITWISE_XOR, x, mirror);
      y = add(OP_BITWISE_XOR, y, mirror);
      const uint32_t change = add(OP_BITWISE_AND, add(OP_BITWISE_XOR, x, y), is_above);
      x = add(OP_BITWISE_XOR, x, change);
      y = add(OP_BITWISE_XOR, y, change);
   }
   index = add(OP_I_ADD, index, add(OP_I_MUL, add(OP_BITWISE_AND, start[1], last_frame), frame_step));
   const uint32_t is_marked = TestMark(&patch, *module, mark, view->operands[0], view->operands[2]);
   std::array<uint32_t, 2> xy;
   for (uint32_t i = 0; i < xy.size(); i++)
   {
      const uint32_t bits = add(OP_SHIFT_RIGHT, add(OP_I_ADD, add(OP_I_MUL, index, factors[i]), half), eight);
      const uint32_t number = patch.bound++, random = patch.bound++, game = patch.bound++;
      xy[i] = patch.bound++;
      Append(patch.words, OP_CONVERT_U_TO_F, {module->float_type, number, bits});
      Append(patch.words, OP_F_MUL, {module->float_type, random, number, scale});
      Append(patch.words, OP_COMPOSITE_EXTRACT, {module->float_type, game, found->operands[1], i});
      Append(patch.words, OP_SELECT, {module->float_type, xy[i], is_marked, random, game});
   }
   const uint32_t selected = patch.bound++;
   Append(patch.words, OP_COMPOSITE_CONSTRUCT, {module->float2_type, selected, xy[0], xy[1]});
   // The game's goes into a variable
   const std::optional<Instruction> store = ReadInstruction(words, found->GetEnd());
   if (!store || store->op != OP_STORE || store->operands.size() != 2 || store->operands[1] != found->operands[1])
      return std::nullopt;
   Append(patch.words, OP_STORE, {store->operands[0], selected});
   patch.words.insert(patch.words.end(), words.begin() + store->GetEnd(), words.end());
   patch.words[BOUND_WORD] = patch.bound;
   return patch.words;
}
} // namespace Youngblood
