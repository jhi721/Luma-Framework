#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "RayPatch.hpp"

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

   Patch patch(words, *module);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_GLASS);
   const uint32_t zero = patch.AddFloat(0.f), half = patch.AddFloat(0.5f), one = patch.AddFloat(1.f), last_hit = patch.AddFloat(float(GLASS_HIT_STEPS - 1)), last_distance = patch.AddFloat(GLASS_LAST_DISTANCE);
   const uint32_t hit_steps = patch.AddUint(GLASS_HIT_STEPS), first_code = patch.AddUint(GLASS_FIRST_CODE);
   patch.CopyToAndSkip(*write);

   const uint32_t is_marked = TestMark(&patch, *module, mark, *view);
   const uint32_t distance = patch.Extended(module->float_type, FCLAMP, {part, zero, one});
   const uint32_t fade = patch.Extended(module->float_type, SQRT, {patch.Float(OP_F_SUB, one, distance)}); // Not 0: there it wrote nothing
   const uint32_t hit = patch.Extended(module->float_type, FCLAMP, {patch.Float(OP_F_DIV, texel[3], fade), zero, one});
   const uint32_t hit_code = patch.Add(OP_CONVERT_F_TO_U, module->uint_type, {patch.Float(OP_F_ADD, patch.Float(OP_F_MUL, hit, last_hit), half)});
   const uint32_t root = patch.Extended(module->float_type, SQRT, {distance});
   const uint32_t distance_code = patch.Add(OP_CONVERT_F_TO_U, module->uint_type, {patch.Float(OP_F_ADD, patch.Float(OP_F_MUL, root, last_distance), half)});
   const uint32_t code = patch.Uint(OP_I_ADD, first_code, patch.Uint(OP_I_ADD, patch.Uint(OP_I_MUL, distance_code, hit_steps), hit_code));
   const uint32_t packed = patch.Extract(patch.Extended(module->float2_type, UNPACK_HALF_2X16, {code}), 0);
   const uint32_t alpha = patch.Select(is_marked, packed, texel[3]);
   const uint32_t selected = patch.Add(OP_COMPOSITE_CONSTRUCT, module->definitions.at(write->operands[2]).operands[0], {texel[0], texel[1], texel[2], alpha});
   patch.Append(OP_IMAGE_WRITE, {write->operands[0], write->operands[1], selected});
   return patch.Finish();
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

   Patch patch(words, *module);
   const uint32_t int2_type = module->int2_type != 0 ? module->int2_type : patch.AddType(OP_TYPE_VECTOR, {module->int_type, 2});
   const uint32_t level = patch.AddConstant(module->int_type, 0);
   const uint32_t zero = patch.AddFloat(0.f), one = patch.AddFloat(1.f), end = patch.AddFloat(1.f / GLASS_END), last_distance = patch.AddFloat(GLASS_LAST_DISTANCE), tolerance = patch.AddFloat(GLASS_TOLERANCE), highest_part = patch.AddFloat(1.5f), none = patch.AddFloat(1e9f), hit_scale = patch.AddFloat(1.f / float(GLASS_HIT_STEPS - 1));
   const uint32_t low = patch.AddUint(0xFFFF), sixteen = patch.AddUint(16), first_code = patch.AddUint(GLASS_FIRST_CODE), hit_mask = patch.AddUint(GLASS_HIT_STEPS - 1), hit_bits = patch.AddUint(uint32_t(std::countr_zero(GLASS_HIT_STEPS)));
   patch.CopyTo(sum->GetEnd());

   const uint32_t float4_type = sum->operands[0];
   // Not the filtered reads: a mean of two of these numbers is another one
   const uint32_t coordinate = patch.Add(OP_CONVERT_F_TO_S, int2_type, {pixel});
   constexpr uint32_t LOD = 2; // An image operand
   std::array<uint32_t, 2> layers, alphas, is_packed;
   for (uint32_t i = 0; i < layers.size(); i++)
   {
      layers[i] = patch.Add(OP_IMAGE_FETCH, float4_type, {patch.Add(OP_IMAGE, image_type, {images[i]}), coordinate, LOD, level});
      alphas[i] = patch.Extract(layers[i], 3);
      is_packed[i] = patch.Bool(OP_F_ORD_LESS_THAN, highest_part, alphas[i]);
   }
   const uint32_t bits = patch.Extended(module->uint_type, PACK_HALF_2X16, {patch.Add(OP_COMPOSITE_CONSTRUCT, module->float2_type, {alphas[0], alphas[1]})});
   const uint32_t part = patch.Extended(module->float_type, FCLAMP, {patch.Float(OP_F_MUL, distance, end), zero, one});
   const uint32_t own = patch.Float(OP_F_MUL, patch.Extended(module->float_type, SQRT, {part}), last_distance);
   const std::array<uint32_t, 2> halves = {patch.Uint(OP_BITWISE_AND, bits, low), patch.Uint(OP_SHIFT_RIGHT, bits, sixteen)};
   std::array<uint32_t, 2> differences, hits;
   for (uint32_t i = 0; i < layers.size(); i++)
   {
      const uint32_t code = patch.Uint(OP_I_SUB, halves[i], first_code);
      const uint32_t other = patch.Add(OP_CONVERT_U_TO_F, module->float_type, {patch.Uint(OP_SHIFT_RIGHT, code, hit_bits)});
      const uint32_t difference = patch.Extended(module->float_type, FABS, {patch.Float(OP_F_SUB, other, own)});
      differences[i] = patch.Select(is_packed[i], difference, none);
      hits[i] = patch.Float(OP_F_MUL, patch.Add(OP_CONVERT_U_TO_F, module->float_type, {patch.Uint(OP_BITWISE_AND, code, hit_mask)}), hit_scale);
   }
   const uint32_t is_second = patch.Bool(OP_F_ORD_LESS_THAN, differences[1], differences[0]);
   const uint32_t is_own = patch.Bool(OP_F_ORD_LESS_THAN, patch.Extended(module->float_type, FMIN, {differences[0], differences[1]}), tolerance);
   const uint32_t has_distance = patch.Bool(OP_LOGICAL_OR, is_packed[0], is_packed[1]);
   const uint32_t fade = patch.Extended(module->float_type, SQRT, {patch.Float(OP_F_SUB, one, part)});
   std::array<uint32_t, 4> result;
   for (uint32_t i = 0; i < result.size(); i++)
   {
      const uint32_t nearest = i < 3 ? patch.Select(is_second, patch.Extract(layers[1], i), patch.Extract(layers[0], i)) : patch.Float(OP_F_MUL, patch.Select(is_second, hits[1], hits[0]), fade);
      result[i] = patch.Select(has_distance, patch.Select(is_own, nearest, zero), patch.Extract(sum->operands[1], i));
   }
   const uint32_t selected = patch.Add(OP_COMPOSITE_CONSTRUCT, float4_type, {result[0], result[1], result[2], result[3]});
   // The game's goes into a variable
   const std::optional<Instruction> store = ReadInstruction(words, sum->GetEnd());
   if (!store || store->op != OP_STORE || store->operands.size() != 2 || store->operands[1] != sum->operands[1])
      return std::nullopt;
   patch.CopyToAndSkip(*store);
   patch.Append(OP_STORE, {store->operands[0], selected});
   return patch.Finish();
}
} // namespace Youngblood
