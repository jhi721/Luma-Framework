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

// What Luma changes in the rays of the reflections, each on its own:
// - Jitter: through the point of the pixel that the frame's jitter samples. The game has the sign of its x wrong.
// - Offset: closer to the surface. The game's start 1.7 cm above it for each meter of view depth, and what touches it comes off in the reflection.
// - Distance: the length of the rays, negated, in the image's alpha, for the blur by the roughness.
namespace DoomEternal {
constexpr std::array<uint32_t, 2> FULL_RAY_SHADERS = {0x54908FAA, 0xCB919A93}; // "raygenreflections": NVIDIA and Intel, AMD
constexpr std::array<uint32_t, 2> SCALED_RAY_SHADERS = {0x83FC0F99, 0xAF98A630}; // "raygenreflectionstemporalupscale". They have no distance.

enum RayChange : uint32_t // Bits. 4 changes nothing.
{
   RAY_CHANGE_JITTER = 1,
   RAY_CHANGE_OFFSET = 2,
   RAY_CHANGE_DISTANCE = 8,
   RAY_CHANGES_END = 16,
};

// The switch: the bits / 4096 on top of a multiple of 1/16 in "r_raytracingTextureLodBias". What the rays hit adds that to a mip level, where
// it's nothing: samplers have 1/256 of a level at best, all of the bits are 11 / 4096.
constexpr float RAY_MARK_UNIT = 1.f / 16.f;
constexpr float RAY_MARK_STEP = 1.f / 4096.f;
constexpr float RAY_MARK_TOLERANCE = 1.f / 256.f; // In steps. The marks are exact, a bias like 0.001 isn't one: 4.096 steps.

// In meters: for each meter of view depth, and at least
constexpr float RAY_OFFSET_SCALE = 0.0005f, RAY_OFFSET_MIN = 0.002f;

constexpr float RAY_LONGEST = 65504.f; // In the image's half floats

// The player's own bias without a change, else the nearest multiple of 1/16 with the mark
inline float MarkRays(float lod_bias, uint32_t changes)
{
   return changes != 0 ? std::round(lod_bias / RAY_MARK_UNIT) * RAY_MARK_UNIT + float(changes) * RAY_MARK_STEP : lod_bias;
}

namespace Rays {
using Luma::Shaders::Spirv::Instruction;

constexpr uint32_t OP_FUNCTION_CALL = 57, OP_CONVERT_F_TO_U = 109, OP_CONVERT_U_TO_F = 112, OP_F_NEGATE = 127, OP_VECTOR_TIMES_SCALAR = 142, OP_LOGICAL_AND = 167, OP_SELECT = 169;
constexpr uint32_t OP_I_NOT_EQUAL = 171, OP_U_LESS_THAN = 176, OP_F_ORD_LESS_THAN = 184, OP_BITWISE_AND = 199, OP_LABEL = 248, OP_TRACE_RAY = 4445;
constexpr uint32_t FABS = 4, FRACT = 10, FMIN = 37, FMAX = 40; // Of GLSL.std.450
constexpr uint32_t STORAGE_UNIFORM = 2;

// The view's constants, set 0 b0: the member and its offset
constexpr uint32_t LOD_BIAS_MEMBER = 90, LOD_BIAS_OFFSET = 984; // "raytracingtexturelodbias"
constexpr uint32_t COMPOSITE_BINDING = 24; // "imagebufferreflectionscomposite"

struct Module
{
   std::unordered_map<uint32_t, Instruction> definitions; // By id, of what has a type and a result, and of pointers and structs
   std::vector<Instruction> code; // All of the functions
   uint32_t extended = 0, bool_type = 0, uint_type = 0, float_type = 0, float2_type = 0, float3_type = 0, float4_type = 0, float_pointer = 0;
   uint32_t view = 0, composite = 0; // Variables
   size_t first_function = 0;

   // The operands after the type and the result, empty for another instruction
   std::span<const uint32_t> Find(uint32_t id, uint32_t op, size_t count) const
   {
      const auto it = definitions.find(id);
      return it != definitions.end() && it->second.op == op && it->second.operands.size() == 2 + count ? it->second.operands.subspan(2) : std::span<const uint32_t>();
   }

   // Of what an operand of another one is. Empty when that one wasn't found either.
   std::span<const uint32_t> Find(std::span<const uint32_t> user, size_t operand, uint32_t op, size_t count) const { return !user.empty() ? Find(user[operand], op, count) : user; }

   uint32_t GetType(uint32_t id) const
   {
      const auto it = definitions.find(id);
      return it != definitions.end() ? it->second.operands[0] : 0;
   }

   bool IsConstant(uint32_t id, uint32_t value) const
   {
      const std::span<const uint32_t> constant = Find(id, Luma::Shaders::Spirv::OP_CONSTANT, 1);
      return !constant.empty() && constant[0] == value;
   }

   bool IsNumber(uint32_t id, float value) const { return IsConstant(id, std::bit_cast<uint32_t>(value)); }

   // Null for none and for several
   template <typename IsWanted>
   const Instruction* FindOnly(uint32_t op, size_t operands, IsWanted&& is_wanted) const
   {
      const Instruction* found = nullptr;
      for (const Instruction& instruction : code)
      {
         if (instruction.op != op || instruction.operands.size() != operands || !is_wanted(instruction.operands))
            continue;
         if (found)
            return nullptr;
         found = &instruction;
      }
      return found;
   }
};

// None without a type or a variable that all changes need
inline std::optional<Module> Read(std::span<const uint32_t> words)
{
   using namespace Luma::Shaders::Spirv;
   if (words.size() <= HEADER_WORDS)
      return std::nullopt;
   Module module;
   std::unordered_map<uint32_t, uint32_t> bindings, sets; // By variable
   std::vector<std::span<const uint32_t>> offsets; // Of structs' members
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         return std::nullopt;
      at = instruction->GetEnd();
      const std::span<const uint32_t> operands = instruction->operands;
      if (instruction->op == OP_FUNCTION && module.first_function == 0)
         module.first_function = instruction->begin;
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
         if (operands.size() == 3 && operands[1] == BINDING)
            bindings[operands[0]] = operands[2];
         if (operands.size() == 3 && operands[1] == DESCRIPTOR_SET)
            sets[operands[0]] = operands[2];
         break;
      case OP_MEMBER_DECORATE:
         if (operands.size() == 4 && operands[2] == OFFSET)
            offsets.push_back(operands);
         break;
      case OP_TYPE_BOOL:
         if (operands.size() == 1)
            module.bool_type = operands[0];
         break;
      case OP_TYPE_INT:
         if (operands.size() == 3 && operands[1] == 32 && operands[2] == 0)
            module.uint_type = operands[0];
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
         if (operands.size() == 3 && operands[1] == module.float_type && operands[2] == 4)
            module.float4_type = operands[0];
         break;
      case OP_TYPE_POINTER:
         if (operands.size() != 3)
            return std::nullopt;
         if (operands[1] == STORAGE_UNIFORM && operands[2] == module.float_type)
            module.float_pointer = operands[0];
         module.definitions[operands[0]] = *instruction;
         break;
      case OP_TYPE_STRUCT:
         if (operands.empty())
            return std::nullopt;
         module.definitions[operands[0]] = *instruction;
         break;
      case OP_VARIABLE:
      case OP_CONSTANT:
      case OP_LOAD:
      case OP_ACCESS_CHAIN:
      case OP_COMPOSITE_CONSTRUCT:
      case OP_FUNCTION_CALL:
      case OP_F_ADD:
      case OP_F_SUB:
      case OP_VECTOR_TIMES_SCALAR:
      case OP_EXT_INST:
         if (operands.size() < 3)
            return std::nullopt;
         module.definitions[operands[1]] = *instruction;
         break;
      default: break;
      }
   }
   const auto find_variable = [&](uint32_t binding) {
      const auto found = std::ranges::find_if(bindings, [&](const auto& entry) { return entry.second == binding && sets.contains(entry.first) && sets.at(entry.first) == 0 && !module.Find(entry.first, OP_VARIABLE, 1).empty(); });
      return found != bindings.end() ? found->first : 0;
   };
   module.view = find_variable(0);
   module.composite = find_variable(COMPOSITE_BINDING);
   if (module.view == 0 || module.extended == 0 || module.bool_type == 0 || module.uint_type == 0 || module.float2_type == 0 || module.float3_type == 0 || module.float4_type == 0 || module.float_pointer == 0)
      return std::nullopt;

   const auto pointer = module.definitions.find(module.GetType(module.view));
   const auto block = pointer != module.definitions.end() && pointer->second.op == OP_TYPE_POINTER ? module.definitions.find(pointer->second.operands[2]) : module.definitions.end();
   const auto has_member = [&](uint32_t member, uint32_t type, uint32_t offset) {
      const std::span<const uint32_t> members = block->second.operands.subspan(1);
      return members.size() > member && members[member] == type && std::ranges::any_of(offsets, [&](std::span<const uint32_t> known) { return known[0] == block->first && known[1] == member && known[3] == offset; });
   };
   if (block == module.definitions.end() || block->second.op != OP_TYPE_STRUCT || !has_member(LOD_BIAS_MEMBER, module.float_type, LOD_BIAS_OFFSET))
      return std::nullopt;
   return module;
}

// The changed module: a copy of the game's up to a place that moves on, with instructions of its own in between
class Patch
{
public:
   // The constants come first, before the first function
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
   void CopyToAndSkip(const Instruction& instruction)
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
   uint32_t Add(uint32_t op, uint32_t type, std::initializer_list<uint32_t> operands)
   {
      Luma::Shaders::Spirv::Append(words, op, {type, bound}, std::span(operands.begin(), operands.size()));
      return bound++;
   }

   uint32_t AddUint(uint32_t value) { return Add(Luma::Shaders::Spirv::OP_CONSTANT, module.uint_type, {value}); }

   uint32_t AddFloat(float value) { return Add(Luma::Shaders::Spirv::OP_CONSTANT, module.float_type, {std::bit_cast<uint32_t>(value)}); }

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

// Where the full size shaders have what the distance needs
struct DistancePlaces
{
   const Instruction* hit = nullptr; // The address of the ray's length
   const Instruction* write = nullptr; // To the composite
};

inline std::optional<DistancePlaces> FindDistancePlaces(const Module& module)
{
   using namespace Luma::Shaders::Spirv;
   if (module.composite == 0)
      return std::nullopt;

   const Instruction* write = module.FindOnly(OP_IMAGE_WRITE, 3, [&](std::span<const uint32_t> operands) {
      const std::span<const uint32_t> image = module.Find(operands[0], OP_LOAD, 1);
      return !image.empty() && image[0] == module.composite;
   });
   if (!write || module.GetType(write->operands[2]) != module.float4_type)
      return std::nullopt;

   // The first ray's of the two, against the opaque scene
   const auto is_trace = [](const Instruction& instruction) { return instruction.op == OP_TRACE_RAY && instruction.operands.size() == 11; };
   const auto trace = std::ranges::find_if(module.code, is_trace);
   if (std::ranges::count_if(module.code, is_trace) != 2)
      return std::nullopt;
   const auto hit = std::ranges::find_if(module.code, [&](const Instruction& chain) {
      if (chain.op != OP_ACCESS_CHAIN || chain.operands.size() != 4 || chain.operands[2] != trace->operands[10])
         return false;
      const auto pointer = module.definitions.find(chain.operands[0]);
      return pointer != module.definitions.end() && pointer->second.op == OP_TYPE_POINTER && pointer->second.operands[2] == module.float_type;
   });
   if (hit == module.code.end())
      return std::nullopt;
   return DistancePlaces{.hit = &*hit, .write = write};
}
} // namespace Rays

// None for another shader, or one that isn't as expected
inline std::optional<std::vector<uint32_t>> PatchRays(uint32_t hash, std::span<const uint32_t> code)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   constexpr float GAME_OFFSET = 0.001f; // Over the raw depth
   const bool has_distance = std::ranges::contains(FULL_RAY_SHADERS, hash);
   if (!has_distance && !std::ranges::contains(SCALED_RAY_SHADERS, hash))
      return std::nullopt;
   const std::optional<Module> module = Read(code);
   if (!module)
      return std::nullopt;

   // "GetPosition(uv + jitter * 0.5, view_depth)"
   const auto has_jitter = [&](uint32_t sum) {
      const std::span<const uint32_t> scaled = module->GetType(sum) == module->float2_type ? module->Find(module->Find(sum, OP_F_ADD, 2), 1, OP_VECTOR_TIMES_SCALAR, 2) : std::span<const uint32_t>();
      return !scaled.empty() && module->IsNumber(scaled[1], 0.5f);
   };
   const Instruction* position = module->FindOnly(OP_FUNCTION_CALL, 5, [&](std::span<const uint32_t> operands) { return operands[0] == module->float3_type && has_jitter(operands[3]); });
   // "0.001 / (1 - depth)"
   const Instruction* offset = module->FindOnly(OP_F_DIV, 4, [&](std::span<const uint32_t> operands) {
      const std::span<const uint32_t> depth = module->Find(operands[3], OP_F_SUB, 2);
      return module->IsNumber(operands[2], GAME_OFFSET) && !depth.empty() && module->IsNumber(depth[0], 1.f);
   });
   const std::optional<DistancePlaces> places = has_distance ? FindDistancePlaces(*module) : std::nullopt;
   if (!position || !offset || (has_distance && !places))
      return std::nullopt;

   // All in one block, in this order
   const Instruction& moved = module->definitions.at(position->operands[3]);
   const size_t last = places ? places->write->begin : offset->begin;
   if (moved.begin > position->begin || position->begin > offset->begin || offset->begin > last ||
      std::ranges::any_of(module->code, [&](const Instruction& instruction) { return instruction.op == OP_LABEL && instruction.begin > moved.begin && instruction.begin < last; }))
      return std::nullopt;

   Patch patch(code, *module);
   const uint32_t half = patch.AddFloat(0.5f), no_bits = patch.AddUint(0);
   const uint32_t bias_member = patch.AddUint(LOD_BIAS_MEMBER), units = patch.AddFloat(1.f / RAY_MARK_UNIT), steps_in_unit = patch.AddFloat(RAY_MARK_UNIT / RAY_MARK_STEP);
   const uint32_t tolerance = patch.AddFloat(RAY_MARK_TOLERANCE), changes_end = patch.AddUint(RAY_CHANGES_END);
   const uint32_t jitter_bit = patch.AddUint(RAY_CHANGE_JITTER), offset_bit = patch.AddUint(RAY_CHANGE_OFFSET), distance_bit = places ? patch.AddUint(RAY_CHANGE_DISTANCE) : 0;
   const uint32_t offset_scale = patch.AddFloat(RAY_OFFSET_SCALE), offset_min = patch.AddFloat(RAY_OFFSET_MIN), longest = places ? patch.AddFloat(RAY_LONGEST) : 0;

   // The changes that are on: what is above the last multiple of 1/16 has to be a whole number of steps, below the bits' end
   patch.CopyToAndSkip(moved);
   const uint32_t bias = patch.Add(OP_LOAD, module->float_type, {patch.Add(OP_ACCESS_CHAIN, module->float_pointer, {module->view, bias_member})});
   const uint32_t steps = patch.Float(OP_F_MUL, patch.Extended(module->float_type, FRACT, {patch.Float(OP_F_MUL, bias, units)}), steps_in_unit);
   const uint32_t bits = patch.Add(OP_CONVERT_F_TO_U, module->uint_type, {patch.Float(OP_F_ADD, steps, half)});
   const uint32_t distance = patch.Extended(module->float_type, FABS, {patch.Float(OP_F_SUB, steps, patch.Add(OP_CONVERT_U_TO_F, module->float_type, {bits}))});
   const uint32_t is_mark = patch.Bool(OP_LOGICAL_AND, patch.Bool(OP_F_ORD_LESS_THAN, distance, tolerance), patch.Bool(OP_U_LESS_THAN, bits, changes_end));
   const auto test = [&](uint32_t change) {
      return patch.Bool(OP_LOGICAL_AND, is_mark, patch.Bool(OP_I_NOT_EQUAL, patch.Uint(OP_BITWISE_AND, bits, change), no_bits));
   };

   // Jitter
   const uint32_t jitter = moved.operands[3], jitter_x = patch.Extract(jitter, 0);
   const uint32_t x = patch.Select(test(jitter_bit), patch.Add(OP_F_NEGATE, module->float_type, {jitter_x}), jitter_x), y = patch.Extract(jitter, 1);
   patch.Append(OP_F_ADD, {moved.operands[0], moved.operands[1], moved.operands[2], patch.Add(OP_COMPOSITE_CONSTRUCT, module->float2_type, {x, y})});

   // Offset
   patch.CopyToAndSkip(*offset);
   const uint32_t game_offset = patch.Float(OP_F_DIV, offset->operands[2], offset->operands[3]);
   const uint32_t near_offset = patch.Extended(module->float_type, FMAX, {patch.Float(OP_F_MUL, position->operands[4], offset_scale), offset_min});
   patch.Append(OP_SELECT, {offset->operands[0], offset->operands[1], test(offset_bit), near_offset, game_offset});

   if (places)
   {
      // After Core's clamp, which would make it positive
      patch.CopyToAndSkip(*places->write);
      const uint32_t texel = places->write->operands[2];
      const uint32_t hit = patch.Add(OP_LOAD, module->float_type, {patch.Add(OP_ACCESS_CHAIN, places->hit->operands[0], {places->hit->operands[2], places->hit->operands[3]})});
      const uint32_t length = patch.Add(OP_F_NEGATE, module->float_type, {patch.Extended(module->float_type, FMIN, {hit, longest})});
      const uint32_t alpha = patch.Select(test(distance_bit), length, patch.Extract(texel, 3));
      const uint32_t color = patch.Add(OP_COMPOSITE_CONSTRUCT, module->float4_type, {patch.Extract(texel, 0), patch.Extract(texel, 1), patch.Extract(texel, 2), alpha});
      patch.Append(OP_IMAGE_WRITE, {places->write->operands[0], places->write->operands[1], color});
   }
   return patch.Finish();
}
} // namespace DoomEternal
