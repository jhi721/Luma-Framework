#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "RayPatch.hpp"
#include "TaaInputs.hpp"

// What Luma changes in the rays of the reflections, each on its own:
// - Jitter: through the point of the pixel that the frame's jitter samples, for DLSS Ray Reconstruction. The game's own start a quarter of a pixel to either
//   side of the middle in turn, whatever the jitter, which its TAA makes nothing of.
// - Offset: closer to the surface. The game's start 7.5 cm above one that is 10 m away, and what touches it comes off in the reflection.
// - Lobe: nearly all of the directions that the material asks for, for DLSS Ray Reconstruction. The game leaves out the outer quarter against noise.
// - Noise: random numbers that are even over the pixels next to each other, for the reflections' blur. The game's are white noise, which Ray Reconstruction wants.
// RayHitPatch.hpp has the changes of what they hit, GlassPatch.hpp those of the glass.
namespace Youngblood {
constexpr uint32_t RAY_JITTER_PHASES = 32; // How many the engine has to have while the rays follow them

// Along the normal, in meters: a constant and what each meter of view depth adds
constexpr float2 GAME_RAY_OFFSET = {0.005f, 0.007f};
constexpr float2 RAY_OFFSET = {0.001f, 0.0015f};

// What the first random number of a direction is multiplied by. Not 1: the last directions are at the horizon.
constexpr float GAME_RAY_LOBE = 0.75f, RAY_LOBE = 0.95f;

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
   for (const Instruction& select : module->code)
   {
      if (select.op != OP_SELECT || select.operands.size() != 5 || !module->IsNumber(select.operands[3], GAME_OFFSET) || !module->IsNumber(select.operands[4], -GAME_OFFSET))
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
   const std::span<const uint32_t> number = module->Find(frame, 0, OP_LOAD, 1);
   const std::span<const uint32_t> address = module->Find(number, 0, OP_ACCESS_CHAIN, 3);
   if (address.empty() || !module->IsConstant(address[1], FRAME_ROW) || !module->IsConstant(address[2], 0) || module->definitions.at(parity[0]).operands[0] != module->int_type)
      return std::nullopt;
   const Instruction& frame_address = module->definitions.at(number[0]);
   if (!module->IsFloatPointer(frame_address.operands[0]))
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
      const std::span<const uint32_t> loaded = module->Find(product, 0, OP_LOAD, 1);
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

   Patch patch(words, *module);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_JITTER);
   const uint32_t last_phase = patch.AddConstant(module->int_type, RAY_JITTER_PHASES - 1), phase_count = patch.AddUint(RAY_JITTER_PHASES);
   std::array<uint32_t, RAY_JITTER_PHASES> offsets;
   for (uint32_t phase = 0; phase < RAY_JITTER_PHASES; phase++)
   {
      // The image moved by the jitter: what is in the middle of a pixel now was this far from it
      const float2 jitter = GetJitter(phase);
      const uint32_t x = patch.AddFloat(-jitter.x), y = patch.AddFloat(-jitter.y);
      offsets[phase] = patch.Add(OP_CONSTANT_COMPOSITE, module->float2_type, {x, y});
   }
   const uint32_t table_type = patch.AddType(OP_TYPE_ARRAY, {module->float2_type, phase_count});
   const uint32_t table_pointer = patch.AddType(OP_TYPE_POINTER, {STORAGE_FUNCTION, table_type});
   const uint32_t table = patch.Add(OP_CONSTANT_COMPOSITE, table_type, offsets);

   patch.CopyTo(found->variables);
   const uint32_t variable = patch.Add(OP_VARIABLE, table_pointer, {STORAGE_FUNCTION, table});
   patch.CopyToAndSkip(sum);

   const uint32_t is_marked = TestMark(&patch, *module, mark, frame_address);
   const uint32_t phase = patch.Add(OP_BITWISE_AND, module->int_type, {parity[0], last_phase});
   const uint32_t jitter = patch.Add(OP_LOAD, module->float2_type, {patch.Add(OP_ACCESS_CHAIN, module->float2_pointer, {variable, phase})});
   std::array<uint32_t, 2> xy;
   for (uint32_t i = 0; i < xy.size(); i++) // A vector's selection would need a vector of conditions
      xy[i] = patch.Select(is_marked, patch.Extract(jitter, i), game_offset);
   const uint32_t selected = patch.Add(OP_COMPOSITE_CONSTRUCT, module->float2_type, xy);
   patch.Append(OP_F_ADD, {sum.operands[0], sum.operands[1], sum.operands[2], selected});
   return patch.Finish();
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
      if (operands.size() != 4 || !module->IsNumber(operands[2], GAME_RAY_OFFSET.x))
         continue;
      const std::span<const uint32_t> factors = module->Find(operands[3], OP_F_MUL, 2);
      if (factors.empty() || !module->IsNumber(factors[0], GAME_RAY_OFFSET.y))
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

   Patch patch(words, *module);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_OFFSET);
   const uint32_t constant = patch.AddFloat(RAY_OFFSET.x), factor = patch.AddFloat(RAY_OFFSET.y);
   patch.CopyToAndSkip(*product);
   const uint32_t is_marked = TestMark(&patch, *module, mark, *longest);
   const uint32_t selected_constant = patch.Select(is_marked, constant, sum->operands[2]);
   const uint32_t selected_factor = patch.Select(is_marked, factor, product->operands[2]);
   patch.Append(OP_F_MUL, {product->operands[0], product->operands[1], selected_factor, product->operands[3]});
   patch.CopyToAndSkip(*sum);
   patch.Append(OP_F_ADD, {sum->operands[0], sum->operands[1], selected_constant, sum->operands[3]});
   return patch.Finish();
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

   Patch patch(words, *module);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_LOBE);
   const uint32_t lobe = patch.AddFloat(RAY_LOBE);
   patch.CopyToAndSkip(*found);
   const uint32_t is_marked = TestMark(&patch, *module, mark, *view);
   patch.Append(OP_STORE, {found->operands[0], patch.Select(is_marked, lobe, found->operands[1])});
   return patch.Finish();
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
      const std::span<const uint32_t> masked = module->Find(number, 0, OP_BITWISE_AND, 2);
      const std::span<const uint32_t> mask = module->Find(masked, 1, OP_COMPOSITE_CONSTRUCT, 2);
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
   const std::span<const uint32_t> tile = module->Find(start, 0, OP_I_ADD, 2);
   const std::span<const uint32_t> row = module->Find(tile, 0, OP_I_MUL, 2);
   if (row.empty() || !module->IsConstant(row[1], TILE))
      return std::nullopt;

   Patch patch(words, *module);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_NOISE);
   const uint32_t zero = patch.AddUint(0), one = patch.AddUint(1), three = patch.AddUint(3), eight = patch.AddUint(8), last = patch.AddUint((1 << CURVE_LEVELS) - 1), last_frame = patch.AddUint(LAST_FRAME), frame_step = patch.AddUint(FRAME_STEP), half = patch.AddUint(1u << 31);
   const std::array<uint32_t, 2> factors = {patch.AddUint(SEQUENCE[0]), patch.AddUint(SEQUENCE[1])};
   const uint32_t scale = patch.AddFloat(1.f / RANDOM_END);
   std::array<uint32_t, CURVE_LEVELS> levels, places;
   for (uint32_t level = 0; level < CURVE_LEVELS; level++)
   {
      levels[level] = patch.AddUint(level);
      places[level] = patch.AddUint(level * 2);
   }
   patch.CopyTo(found->GetEnd());

   uint32_t x = patch.Uint(OP_BITWISE_AND, tile[1], last), y = patch.Uint(OP_BITWISE_AND, row[0], last), index = zero;
   for (uint32_t level = CURVE_LEVELS; level-- > 0;)
   {
      const uint32_t right = patch.Uint(OP_BITWISE_AND, patch.Uint(OP_SHIFT_RIGHT, x, levels[level]), one), below = patch.Uint(OP_BITWISE_AND, patch.Uint(OP_SHIFT_RIGHT, y, levels[level]), one);
      index = patch.Uint(OP_BITWISE_OR, index, patch.Uint(OP_SHIFT_LEFT, patch.Uint(OP_BITWISE_XOR, patch.Uint(OP_I_MUL, right, three), below), places[level]));
      // In the upper half x and y change places, and in its right part both are mirrored first
      const uint32_t is_above = patch.Uint(OP_I_SUB, below, one); // All bits
      const uint32_t mirror = patch.Uint(OP_BITWISE_AND, patch.Uint(OP_BITWISE_AND, patch.Uint(OP_I_SUB, zero, right), is_above), last);
      x = patch.Uint(OP_BITWISE_XOR, x, mirror);
      y = patch.Uint(OP_BITWISE_XOR, y, mirror);
      const uint32_t change = patch.Uint(OP_BITWISE_AND, patch.Uint(OP_BITWISE_XOR, x, y), is_above);
      x = patch.Uint(OP_BITWISE_XOR, x, change);
      y = patch.Uint(OP_BITWISE_XOR, y, change);
   }
   index = patch.Uint(OP_I_ADD, index, patch.Uint(OP_I_MUL, patch.Uint(OP_BITWISE_AND, start[1], last_frame), frame_step));
   const uint32_t is_marked = TestMark(&patch, *module, mark, *view);
   std::array<uint32_t, 2> xy;
   for (uint32_t i = 0; i < xy.size(); i++)
   {
      const uint32_t bits = patch.Uint(OP_SHIFT_RIGHT, patch.Uint(OP_I_ADD, patch.Uint(OP_I_MUL, index, factors[i]), half), eight);
      const uint32_t random = patch.Float(OP_F_MUL, patch.Add(OP_CONVERT_U_TO_F, module->float_type, {bits}), scale);
      xy[i] = patch.Select(is_marked, random, patch.Extract(found->operands[1], i));
   }
   const uint32_t selected = patch.Add(OP_COMPOSITE_CONSTRUCT, module->float2_type, xy);
   // The game's goes into a variable
   const std::optional<Instruction> store = ReadInstruction(words, found->GetEnd());
   if (!store || store->op != OP_STORE || store->operands.size() != 2 || store->operands[1] != found->operands[1])
      return std::nullopt;
   patch.CopyToAndSkip(*store);
   patch.Append(OP_STORE, {store->operands[0], selected});
   return patch.Finish();
}
} // namespace Youngblood
