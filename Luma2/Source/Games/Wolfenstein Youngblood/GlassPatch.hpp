#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "RayJitterPatch.hpp"

// The traced reflections of glass: each pane gets those of its own. The game traces two layers of panes and adds up both in every pane, so two panes behind each
// other show the sum of their reflections twice, and a pane whose ray missed shows the other one's in the place of its own image based light.
// A layer's image has the light, and in the alpha how much of it counts, "sqrt(1 - distance / 50 m) * hit". The rays write the pane's distance there too,
// as a number from 2 on that the panes look for, so these need no switch of their own. To a pane as the game has it, while Luma is off, it's all of the light.
namespace Youngblood {
constexpr uint32_t GLASS_RAY_SHADER = RAY_SHADERS[1];
constexpr std::array<uint32_t, 2> GLASS_SHADERS = {0xEC4CC827, 0xBC6BF50C}; // "glass" and "glassrefraction", in the only set with ray traced reflections (0x31)

// The alpha: the half float with the bits "GLASS_FIRST_CODE + round(sqrt(distance / 50 m) * GLASS_LAST_DISTANCE) * 8 + round(hit * 7)", all of the finite ones
// from 2 on. Steps of 1 cm at 2 m, 2 cm at 8 m and 5 cm at 50 m.
constexpr float GLASS_END = 50.f; // The game's, in meters: no rays from there on
constexpr uint32_t GLASS_FIRST_CODE = 0x4000, GLASS_HIT_STEPS = 8;
constexpr float GLASS_LAST_DISTANCE = 1919.f;
constexpr float GLASS_TOLERANCE = 1.5f; // In steps. The pane's distance comes from a half float, which is up to half a step off, also where the GPU rounds it down.

namespace Rays {
constexpr uint32_t OP_IMAGE = 100, OP_IMAGE_FETCH = 95, OP_CONVERT_S_TO_F = 111;
constexpr uint32_t PACK_HALF_2X16 = 58, UNPACK_HALF_2X16 = 62; // Of GLSL.std.450

// Appends instructions with one result each, and returns its id
struct Writer
{
   Patch* patch;
   const Module& module;

   uint32_t Add(uint32_t op, uint32_t type, std::initializer_list<uint32_t> operands)
   {
      Luma::Shaders::Spirv::Append(patch->words, op, {type, patch->bound}, std::span(operands.begin(), operands.size()));
      return patch->bound++;
   }

   uint32_t Float(uint32_t op, uint32_t a, uint32_t b) { return Add(op, module.float_type, {a, b}); }

   uint32_t Uint(uint32_t op, uint32_t a, uint32_t b) { return Add(op, module.uint_type, {a, b}); }

   uint32_t Bool(uint32_t op, uint32_t a, uint32_t b) { return Add(op, module.bool_type, {a, b}); }

   uint32_t Select(uint32_t condition, uint32_t a, uint32_t b) { return Add(OP_SELECT, module.float_type, {condition, a, b}); }

   uint32_t Extract(uint32_t type, uint32_t vector, uint32_t index) { return Add(Luma::Shaders::Spirv::OP_COMPOSITE_EXTRACT, type, {vector, index}); }

   uint32_t Extended(uint32_t type, uint32_t function, std::initializer_list<uint32_t> operands)
   {
      Luma::Shaders::Spirv::Append(patch->words, Luma::Shaders::Spirv::OP_EXT_INST, {type, patch->bound, module.extended, function}, std::span(operands.begin(), operands.size()));
      return patch->bound++;
   }
};
} // namespace Rays

// None for another shader, or one that isn't as expected. The alpha becomes "marked ? the number above : alpha".
inline std::optional<std::vector<uint32_t>> PatchGlassRays(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   const std::optional<Module> module = Read(words, hash, std::span(RAY_SHADERS).subspan(1, 1));
   const Instruction* view = module ? module->FindReflectionsRow(3) : nullptr;
   if (!view || module->float2_type == 0)
      return std::nullopt;

   // "distance / 50", and the only image that it writes
   uint32_t part = 0;
   const Instruction* write = nullptr;
   for (const Instruction& instruction : module->code)
   {
      if (instruction.op == OP_F_DIV && instruction.operands.size() == 4 && module->IsNumber(instruction.operands[3], GLASS_END))
      {
         if (part != 0)
            return std::nullopt;
         part = instruction.operands[1];
      }
      else if (instruction.op == OP_IMAGE_WRITE)
      {
         if (write)
            return std::nullopt;
         write = &instruction;
      }
   }
   const std::span<const uint32_t> texel = part != 0 && write && write->operands.size() == 3 ? module->Find(write->operands[2], OP_COMPOSITE_CONSTRUCT, 4) : std::span<const uint32_t>();
   if (texel.empty() || module->Find(texel[3], OP_LOAD, 1).empty() || module->definitions.at(part).operands[0] != module->float_type || module->definitions.at(part).begin > write->begin)
      return std::nullopt;

   Patch patch = {.words = std::vector<uint32_t>(words.begin(), words.begin() + module->first_function), .bound = words[BOUND_WORD]};
   patch.words.reserve(words.size() + 256);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_GLASS);
   const auto number = [&](float value) { return patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(value)); };
   const uint32_t zero = number(0.f), half = number(0.5f), one = number(1.f), last_hit = number(float(GLASS_HIT_STEPS - 1)), last_distance = number(GLASS_LAST_DISTANCE);
   const uint32_t hit_steps = patch.AddConstant(module->uint_type, GLASS_HIT_STEPS), first_code = patch.AddConstant(module->uint_type, GLASS_FIRST_CODE);
   patch.words.insert(patch.words.end(), words.begin() + module->first_function, words.begin() + write->begin);

   Writer writer = {.patch = &patch, .module = *module};
   const uint32_t is_marked = TestMark(&patch, *module, mark, view->operands[0], view->operands[2]);
   const uint32_t distance = writer.Extended(module->float_type, FCLAMP, {part, zero, one});
   const uint32_t fade = writer.Extended(module->float_type, SQRT, {writer.Float(OP_F_SUB, one, distance)}); // Not 0: there it wrote nothing
   const uint32_t hit = writer.Extended(module->float_type, FCLAMP, {writer.Float(OP_F_DIV, texel[3], fade), zero, one});
   const uint32_t hit_code = writer.Add(OP_CONVERT_F_TO_U, module->uint_type, {writer.Float(OP_F_ADD, writer.Float(OP_F_MUL, hit, last_hit), half)});
   const uint32_t root = writer.Extended(module->float_type, SQRT, {distance});
   const uint32_t distance_code = writer.Add(OP_CONVERT_F_TO_U, module->uint_type, {writer.Float(OP_F_ADD, writer.Float(OP_F_MUL, root, last_distance), half)});
   const uint32_t code = writer.Uint(OP_I_ADD, first_code, writer.Uint(OP_I_ADD, writer.Uint(OP_I_MUL, distance_code, hit_steps), hit_code));
   const uint32_t packed = writer.Extract(module->float_type, writer.Extended(module->float2_type, UNPACK_HALF_2X16, {code}), 0);
   const uint32_t alpha = writer.Select(is_marked, packed, texel[3]);
   const uint32_t selected = writer.Add(OP_COMPOSITE_CONSTRUCT, module->definitions.at(write->operands[2]).operands[0], {texel[0], texel[1], texel[2], alpha});
   Append(patch.words, OP_IMAGE_WRITE, {write->operands[0], write->operands[1], selected});
   patch.words.insert(patch.words.end(), words.begin() + write->GetEnd(), words.end());
   patch.words[BOUND_WORD] = patch.bound;
   return patch.words;
}

// None as above. "layer0 + layer1" becomes the layer whose distance is the pane's, or nothing, where one of them has a distance. A pixel without a pane has 0.
inline std::optional<std::vector<uint32_t>> PatchGlass(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   constexpr float DISTANCE_SCALE = 0.01f; // Of the pane's distance as it goes to the image for the rays
   const std::optional<Module> module = Read(words, hash, GLASS_SHADERS);
   if (!module || module->float2_type == 0)
      return std::nullopt;

   const Instruction* sum = nullptr;
   std::array<uint32_t, 2> images = {}; // The loaded ones
   uint32_t uv = 0, distance = 0;
   for (const Instruction& instruction : module->code)
   {
      const std::span<const uint32_t> operands = instruction.operands;
      if (instruction.op == OP_COMPOSITE_CONSTRUCT && operands.size() == 6 && module->IsNumber(operands[5], 1.f))
      {
         const std::span<const uint32_t> scaled = module->Find(operands[4], OP_F_MUL, 2);
         if (scaled.empty() || !module->IsNumber(scaled[1], DISTANCE_SCALE))
            continue;
         if (distance != 0)
            return std::nullopt;
         distance = scaled[0];
      }
      if (instruction.op != OP_F_ADD || operands.size() != 4)
         continue;
      const std::span<const uint32_t> first = module->Find(operands[2], OP_IMAGE_SAMPLE_LOD, 4), second = module->Find(operands[3], OP_IMAGE_SAMPLE_LOD, 4);
      if (first.empty() || second.empty())
         continue;
      if (sum || first[0] == second[0])
         return std::nullopt;
      sum = &instruction;
      images = {first[0], second[0]};
      uv = first[1];
   }
   if (!sum || distance == 0 || module->definitions.at(distance).begin > sum->begin)
      return std::nullopt;
   const std::span<const uint32_t> loaded = module->Find(images[0], OP_LOAD, 1);
   const auto sampled_type = !loaded.empty() ? module->definitions.find(module->definitions.at(images[0]).operands[0]) : module->definitions.end();
   if (sampled_type == module->definitions.end() || sampled_type->second.op != OP_TYPE_SAMPLED_IMAGE)
      return std::nullopt;
   const uint32_t image_type = sampled_type->second.operands[1];

   // The pixel, from "uv = gl_FragCoord.xy * scale", which goes through a variable: the same product
   uint32_t pixel = 0;
   for (const Instruction& instruction : module->code)
   {
      if (instruction.begin > sum->begin)
         break;
      if (instruction.op == OP_F_MUL && instruction.operands.size() == 4 && instruction.operands[0] == module->float2_type && instruction.begin > module->definitions.at(distance).begin)
         pixel = instruction.operands[2];
   }
   const std::span<const uint32_t> position = pixel != 0 ? module->Find(pixel, OP_VECTOR_SHUFFLE, 4) : std::span<const uint32_t>();
   if (uv == 0 || position.empty() || position[2] != 0 || position[3] != 1 || module->fragment_position == 0 || module->Find(position[0], OP_LOAD, 1).empty() || module->Find(position[0], OP_LOAD, 1)[0] != module->fragment_position)
      return std::nullopt;

   Patch patch = {.words = std::vector<uint32_t>(words.begin(), words.begin() + module->first_function), .bound = words[BOUND_WORD]};
   patch.words.reserve(words.size() + 512);
   const auto number = [&](float value) { return patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(value)); };
   const auto integer = [&](uint32_t value) { return patch.AddConstant(module->uint_type, value); };
   uint32_t int2_type = module->int2_type;
   if (int2_type == 0)
   {
      int2_type = patch.bound++;
      Append(patch.words, OP_TYPE_VECTOR, {int2_type, module->int_type, 2});
   }
   const uint32_t level = patch.AddConstant(module->int_type, 0);
   const uint32_t zero = number(0.f), one = number(1.f), end = number(1.f / GLASS_END), last_distance = number(GLASS_LAST_DISTANCE), tolerance = number(GLASS_TOLERANCE), highest_part = number(1.5f), none = number(1e9f), hit_scale = number(1.f / float(GLASS_HIT_STEPS - 1));
   const uint32_t low = integer(0xFFFF), sixteen = integer(16), first_code = integer(GLASS_FIRST_CODE), hit_mask = integer(GLASS_HIT_STEPS - 1), hit_bits = integer(uint32_t(std::countr_zero(GLASS_HIT_STEPS)));
   patch.words.insert(patch.words.end(), words.begin() + module->first_function, words.begin() + sum->GetEnd());

   Writer writer = {.patch = &patch, .module = *module};
   const uint32_t float4_type = sum->operands[0];
   // Not the filtered reads: a mean of two of these numbers is another one
   const uint32_t coordinate = writer.Add(OP_CONVERT_F_TO_S, int2_type, {pixel});
   constexpr uint32_t LOD = 2; // An image operand
   std::array<uint32_t, 2> layers, alphas, is_packed;
   for (uint32_t i = 0; i < layers.size(); i++)
   {
      layers[i] = writer.Add(OP_IMAGE_FETCH, float4_type, {writer.Add(OP_IMAGE, image_type, {images[i]}), coordinate, LOD, level});
      alphas[i] = writer.Extract(module->float_type, layers[i], 3);
      is_packed[i] = writer.Bool(OP_F_ORD_LESS_THAN, highest_part, alphas[i]);
   }
   const uint32_t bits = writer.Extended(module->uint_type, PACK_HALF_2X16, {writer.Add(OP_COMPOSITE_CONSTRUCT, module->float2_type, {alphas[0], alphas[1]})});
   const uint32_t part = writer.Extended(module->float_type, FCLAMP, {writer.Float(OP_F_MUL, distance, end), zero, one});
   const uint32_t own = writer.Float(OP_F_MUL, writer.Extended(module->float_type, SQRT, {part}), last_distance);
   const std::array<uint32_t, 2> halves = {writer.Uint(OP_BITWISE_AND, bits, low), writer.Uint(OP_SHIFT_RIGHT, bits, sixteen)};
   std::array<uint32_t, 2> differences, hits;
   for (uint32_t i = 0; i < layers.size(); i++)
   {
      const uint32_t code = writer.Uint(OP_I_SUB, halves[i], first_code);
      const uint32_t other = writer.Add(OP_CONVERT_U_TO_F, module->float_type, {writer.Uint(OP_SHIFT_RIGHT, code, hit_bits)});
      const uint32_t difference = writer.Extended(module->float_type, FABS, {writer.Float(OP_F_SUB, other, own)});
      differences[i] = writer.Select(is_packed[i], difference, none);
      hits[i] = writer.Float(OP_F_MUL, writer.Add(OP_CONVERT_U_TO_F, module->float_type, {writer.Uint(OP_BITWISE_AND, code, hit_mask)}), hit_scale);
   }
   const uint32_t is_second = writer.Bool(OP_F_ORD_LESS_THAN, differences[1], differences[0]);
   const uint32_t is_own = writer.Bool(OP_F_ORD_LESS_THAN, writer.Extended(module->float_type, FMIN, {differences[0], differences[1]}), tolerance);
   const uint32_t has_distance = writer.Bool(OP_LOGICAL_OR, is_packed[0], is_packed[1]);
   const uint32_t fade = writer.Extended(module->float_type, SQRT, {writer.Float(OP_F_SUB, one, part)});
   std::array<uint32_t, 4> result;
   for (uint32_t i = 0; i < result.size(); i++)
   {
      const uint32_t nearest = i < 3 ? writer.Select(is_second, writer.Extract(module->float_type, layers[1], i), writer.Extract(module->float_type, layers[0], i)) : writer.Float(OP_F_MUL, writer.Select(is_second, hits[1], hits[0]), fade);
      result[i] = writer.Select(has_distance, writer.Select(is_own, nearest, zero), writer.Extract(module->float_type, sum->operands[1], i));
   }
   const uint32_t selected = writer.Add(OP_COMPOSITE_CONSTRUCT, float4_type, {result[0], result[1], result[2], result[3]});
   // The game's goes into a variable
   const std::optional<Instruction> store = ReadInstruction(words, sum->GetEnd());
   if (!store || store->op != OP_STORE || store->operands.size() != 2 || store->operands[1] != sum->operands[1])
      return std::nullopt;
   Append(patch.words, OP_STORE, {store->operands[0], selected});
   patch.words.insert(patch.words.end(), words.begin() + store->GetEnd(), words.end());
   patch.words[BOUND_WORD] = patch.bound;
   return patch.words;
}
} // namespace Youngblood
