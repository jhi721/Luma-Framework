#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <vector>

#include "RayJitterPatch.hpp"

// What Luma changes in the light of what the reflections' rays hit, each on its own and with the switch of RayJitterPatch.hpp:
// - Lights: a hit off the screen gets all of the frame's lights. The game looks them up in the camera's grid, whose cell at the screen's edge has others.
//   The lights behind the camera are only there with "rt_keepLightsOutsideFrustum".
// - View: the lights' highlights and reflectance as seen from where the ray came from. The game takes the direction to the camera.
// - Ambient: its specular part comes from where the hit mirrors to. The game takes the light that falls on the surface from its normal, so metal is flat.
namespace Youngblood {
constexpr std::array<uint32_t, 8> LIT_HIT_SHADERS = {0x2FF1586E, 0x54D9F761, 0x5E2C1568, 0x6614C4E8, 0x73085A05, 0x7E0B569C, 0x86B9A3AF, 0xD7BA0AB7};

constexpr uint32_t MAX_HIT_LIGHTS = 1024; // As many as the game's buffers have room for

namespace Rays {
constexpr uint32_t OP_F_NEGATE = 127, OP_LOGICAL_NOT = 168, OP_LOOP_MERGE = 246, OP_SELECTION_MERGE = 247, OP_BRANCH = 249, OP_BRANCH_CONDITIONAL = 250;
constexpr uint32_t SQRT = 31, INVERSE_SQRT = 32, FMIN = 37, UMIN = 38, FMAX = 40, FCLAMP = 43, FMIX = 46, NORMALIZE = 69; // Of GLSL.std.450
} // namespace Rays

// None for another shader, or one that isn't as expected. "for (i = first; i < last; i++) { light = lights[items[i] & 4095]; ..." becomes, for a hit off
// the screen, "for (i = 0; i < count; i++) { light = lights[i]; if (is a probe) continue; ...". The shader has a flag for such hits, but
// takes one behind the camera for the point of the screen that is opposite to it.
inline std::optional<std::vector<uint32_t>> PatchHitLights(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   constexpr uint32_t ITEM_LIGHT = 4095, KIND = 3, PROBE = 3; // Of an item of the grid, and of a light's flags
   const std::optional<Module> module = Read(words, hash, LIT_HIT_SHADERS);
   const Instruction* view = module ? module->FindReflectionsRow(0) : nullptr;
   if (!view)
      return std::nullopt;
   const std::vector<Instruction>& code = module->code;
   const auto find = [&code](size_t from, uint32_t op) {
      while (from < code.size() && code[from].op != op)
         from++;
      return from;
   };
   const auto is = [&code](size_t at, uint32_t op, size_t count) { return at < code.size() && code[at].op == op && code[at].operands.size() == count; };

   // "On the screen, or without a count of lights", which the game never reads
   size_t flag = 0;
   uint32_t light_count = 0;
   std::span<const uint32_t> position; // The flag's address: of the hit's place on the screen, z is its depth
   uint32_t position_pointer = 0;
   for (size_t at = find(0, OP_LOGICAL_OR); at < code.size(); at = find(at + 1, OP_LOGICAL_OR))
   {
      const std::span<const uint32_t> on_screen = module->Find(code[at].operands[2], OP_F_ORD_EQUAL, 2), no_lights = module->Find(code[at].operands[3], OP_I_EQUAL, 2);
      if (on_screen.empty() || no_lights.empty() || !module->IsConstant(on_screen[1], 0) || !module->IsConstant(no_lights[1], 0))
         continue;
      const std::span<const uint32_t> is_off_screen = module->Find(on_screen[0], OP_LOAD, 1);
      position = !is_off_screen.empty() ? module->Find(is_off_screen[0], OP_ACCESS_CHAIN, 3) : std::span<const uint32_t>();
      if (flag != 0 || position.empty() || !module->IsConstant(position[2], 3))
         return std::nullopt;
      position_pointer = module->definitions.at(is_off_screen[0]).operands[0];
      flag = at;
      light_count = no_lights[0];
   }
   if (flag == 0)
      return std::nullopt;

   // The loop: its first index, its test, the light's number, its flags and the first test that skips it
   const size_t loop = find(flag, OP_LOOP_MERGE);
   if (!is(loop, OP_LOOP_MERGE, 3) || !is(loop - 3, OP_STORE, 2) || !is(loop - 2, OP_BRANCH, 1) || !is(loop - 1, OP_LABEL, 1) || !is(loop + 3, OP_LOAD, 3) || !is(loop + 4, OP_LOAD, 3) || !is(loop + 5, OP_U_LESS_THAN, 4))
      return std::nullopt;
   const Instruction& first = code[loop - 3];
   const uint32_t index = first.operands[0], last = code[loop + 4].operands[2];
   if (code[loop + 3].operands[2] != index || code[loop + 5].operands[2] != code[loop + 3].operands[1] || code[loop + 5].operands[3] != code[loop + 4].operands[1])
      return std::nullopt;
   const size_t item = find(loop, OP_BITWISE_AND), call = find(item, OP_FUNCTION_CALL), test = find(item, OP_SELECTION_MERGE);
   if (!is(item, OP_BITWISE_AND, 4) || !module->IsConstant(code[item].operands[3], ITEM_LIGHT) || !is(item + 1, OP_STORE, 2) || code[item + 1].operands[1] != code[item].operands[1] || !is(item + 2, OP_LOAD, 3) || code[item + 2].operands[2] != index)
      return std::nullopt;
   if (call >= test || code[call].operands[0] != module->uint_type || !is(test - 1, OP_I_NOT_EQUAL, 4) || !is(test + 1, OP_BRANCH_CONDITIONAL, 3) || !is(test + 3, OP_BRANCH, 1) || code[test + 3].operands[0] != code[loop].operands[1])
      return std::nullopt;
   const Instruction& number = code[item + 1];
   const Instruction& skip = code[test + 1];
   if (skip.operands[0] != code[test - 1].operands[1] || skip.operands[1] != code[test + 2].operands[0])
      return std::nullopt;

   Patch patch = {.words = std::vector<uint32_t>(words.begin(), words.begin() + module->first_function), .bound = words[BOUND_WORD]};
   std::vector<uint32_t>& patched = patch.words;
   patched.reserve(words.size() + 256);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_LIGHTS);
   const uint32_t most = patch.AddConstant(module->uint_type, MAX_HIT_LIGHTS), kinds = patch.AddConstant(module->uint_type, KIND), probe = patch.AddConstant(module->uint_type, PROBE);
   const uint32_t z = patch.AddConstant(module->uint_type, 2), no_depth = patch.AddConstant(module->float_type, 0);
   patched.insert(patched.end(), words.begin() + module->first_function, words.begin() + first.begin);

   const uint32_t is_marked = TestMark(&patch, *module, mark, view->operands[0], view->operands[2]);
   const uint32_t address = patch.bound++, depth = patch.bound++, is_ahead = patch.bound++, is_seen = patch.bound++, uses_cell = patch.bound++;
   Append(patched, OP_ACCESS_CHAIN, {position_pointer, address, position[0], position[1], z});
   Append(patched, OP_LOAD, {module->float_type, depth, address});
   Append(patched, OP_F_ORD_LESS_THAN, {module->bool_type, is_ahead, no_depth, depth});
   Append(patched, OP_LOGICAL_AND, {module->bool_type, is_seen, code[flag].operands[2], is_ahead});
   Append(patched, OP_LOGICAL_OR, {module->bool_type, uses_cell, is_seen, code[flag].operands[3]});
   const uint32_t is_off = patch.bound++, takes_all = patch.bound++, count = patch.bound++, begin = patch.bound++, cell_end = patch.bound++, end = patch.bound++;
   Append(patched, OP_LOGICAL_NOT, {module->bool_type, is_off, uses_cell});
   Append(patched, OP_LOGICAL_AND, {module->bool_type, takes_all, is_marked, is_off});
   Append(patched, OP_EXT_INST, {module->uint_type, count, module->extended, UMIN, light_count, most});
   Append(patched, OP_SELECT, {module->uint_type, begin, takes_all, mark.zero, first.operands[1]});
   Append(patched, OP_LOAD, {module->uint_type, cell_end, last});
   Append(patched, OP_SELECT, {module->uint_type, end, takes_all, count, cell_end});
   Append(patched, OP_STORE, {last, end});
   Append(patched, OP_STORE, {index, begin});
   patched.insert(patched.end(), words.begin() + first.GetEnd(), words.begin() + number.begin);

   const uint32_t own = patch.bound++, light = patch.bound++;
   Append(patched, OP_LOAD, {module->uint_type, own, index});
   Append(patched, OP_SELECT, {module->uint_type, light, takes_all, own, number.operands[1]});
   Append(patched, OP_STORE, {number.operands[0], light});
   patched.insert(patched.end(), words.begin() + number.GetEnd(), words.begin() + code[test].begin);

   const uint32_t kind = patch.bound++, is_probe = patch.bound++, is_no_light = patch.bound++, skips = patch.bound++;
   Append(patched, OP_BITWISE_AND, {module->uint_type, kind, code[call].operands[1], kinds});
   Append(patched, OP_I_EQUAL, {module->bool_type, is_probe, kind, probe});
   Append(patched, OP_LOGICAL_AND, {module->bool_type, is_no_light, takes_all, is_probe});
   Append(patched, OP_LOGICAL_OR, {module->bool_type, skips, skip.operands[0], is_no_light});
   patched.insert(patched.end(), words.begin() + code[test].begin, words.begin() + skip.begin);
   Append(patched, OP_BRANCH_CONDITIONAL, {skips, skip.operands[1], skip.operands[2]});
   patched.insert(patched.end(), words.begin() + skip.GetEnd(), words.end());
   patched[BOUND_WORD] = patch.bound;
   return patched;
}

// None as above. "view = normalize(camera - position)" becomes "view = mix(normalize(camera - position), -ray, marked ? 1 : 0)".
inline std::optional<std::vector<uint32_t>> PatchHitView(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   constexpr uint32_t CAMERA_ROW = 1; // Of the view's constants
   const std::optional<Module> module = Read(words, hash, LIT_HIT_SHADERS);
   const Instruction* view = module ? module->FindReflectionsRow(0) : nullptr;
   if (!view || module->float3_type == 0 || module->ray_direction == 0)
      return std::nullopt;
   const Instruction* found = nullptr;
   for (const Instruction& store : module->stores)
   {
      const std::span<const uint32_t> normalized = module->Find(store.operands[1], OP_EXT_INST, 3);
      const std::span<const uint32_t> difference = !normalized.empty() && normalized[1] == NORMALIZE ? module->Find(normalized[2], OP_F_SUB, 2) : std::span<const uint32_t>();
      const std::span<const uint32_t> camera = !difference.empty() ? module->Find(difference[0], OP_VECTOR_SHUFFLE, 5) : std::span<const uint32_t>();
      const std::span<const uint32_t> row = !camera.empty() ? module->Find(camera[0], OP_LOAD, 1) : std::span<const uint32_t>();
      const std::span<const uint32_t> address = !row.empty() ? module->Find(row[0], OP_ACCESS_CHAIN, 2) : std::span<const uint32_t>();
      if (address.empty() || address[0] != view->operands[2] || !module->IsConstant(address[1], CAMERA_ROW))
         continue;
      if (found)
         return std::nullopt;
      found = &store;
   }
   if (!found)
      return std::nullopt;

   Patch patch = {.words = std::vector<uint32_t>(words.begin(), words.begin() + module->first_function), .bound = words[BOUND_WORD]};
   std::vector<uint32_t>& patched = patch.words;
   patched.reserve(words.size() + 128);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_VIEW);
   const uint32_t zero = patch.AddConstant(module->float_type, 0), one = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(1.f));
   patched.insert(patched.end(), words.begin() + module->first_function, words.begin() + found->begin);
   const uint32_t is_marked = TestMark(&patch, *module, mark, view->operands[0], view->operands[2]);
   const uint32_t weight = patch.bound++, weights = patch.bound++, ray = patch.bound++, back = patch.bound++, selected = patch.bound++;
   Append(patched, OP_SELECT, {module->float_type, weight, is_marked, one, zero}); // A vector's selection would need a vector of conditions
   Append(patched, OP_COMPOSITE_CONSTRUCT, {module->float3_type, weights, weight, weight, weight});
   Append(patched, OP_LOAD, {module->float3_type, ray, module->ray_direction});
   Append(patched, OP_F_NEGATE, {module->float3_type, back, ray});
   Append(patched, OP_EXT_INST, {module->float3_type, selected, module->extended, FMIX, found->operands[1], back, weights});
   Append(patched, OP_STORE, {found->operands[0], selected});
   patched.insert(patched.end(), words.begin() + found->GetEnd(), words.end());
   patched[BOUND_WORD] = patch.bound;
   return patched;
}

// None as above. The ambient light is a constant and three slopes: "light(n) = max((base - slope_y * n.y + slope_z * n.z - slope_x * n.x) * scale, 0)".
// "specular = light(normal) * reflectance / pi" becomes "light(marked ? normalize(mix(normal, mirrored, f(smoothness))) : normal) * reflectance / pi",
// with the dominant direction of a GGX lobe from "Moving Frostbite to Physically Based Rendering" (2014) and the alpha of the game's own highlights.
inline std::optional<std::vector<uint32_t>> PatchHitAmbient(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Rays;
   constexpr float GAME_PI = 3.14f;
   const std::optional<Module> module = Read(words, hash, LIT_HIT_SHADERS);
   const Instruction* view = module ? module->FindReflectionsRow(0) : nullptr;
   if (!view || module->float3_type == 0 || module->ray_direction == 0)
      return std::nullopt;
   const auto get_variable = [&](uint32_t value) {
      const std::span<const uint32_t> load = module->Find(value, OP_LOAD, 1);
      return !load.empty() ? load[0] : 0;
   };
   // The one that is stored, the last before a place
   const auto find_store = [&](uint32_t variable, size_t before) {
      const Instruction* found = nullptr;
      for (const Instruction& store : module->stores)
         found = variable != 0 && store.operands[0] == variable && store.begin < before ? &store : found;
      return found;
   };

   // "light * reflectance / pi"
   const Instruction* product = nullptr;
   for (const Instruction& division : module->code)
   {
      if (division.op != OP_F_DIV || division.operands.size() != 4)
         continue;
      const std::span<const uint32_t> pi = module->Find(division.operands[3], OP_COMPOSITE_CONSTRUCT, 3);
      if (pi.empty() || !module->IsNumber(pi[0], GAME_PI) || module->Find(division.operands[2], OP_F_MUL, 2).empty())
         continue;
      if (product)
         return std::nullopt;
      product = &module->definitions.at(division.operands[2]);
   }
   if (!product || product->operands[0] != module->float3_type)
      return std::nullopt;

   // The light: 0, then the one along the normal added to it, and nothing else
   const uint32_t light = get_variable(product->operands[2]);
   const Instruction* lit = find_store(light, product->begin);
   if (!lit || std::ranges::count_if(module->stores, [light](const Instruction& store) { return store.operands[0] == light; }) != 2)
      return std::nullopt;
   const std::span<const uint32_t> sum = module->Find(lit->operands[1], OP_F_ADD, 2);
   const std::span<const uint32_t> clamped = !sum.empty() ? module->Find(sum[1], OP_EXT_INST, 4) : std::span<const uint32_t>();
   const std::span<const uint32_t> scaled = !clamped.empty() && clamped[1] == FMAX ? module->Find(clamped[2], OP_VECTOR_TIMES_SCALAR, 2) : std::span<const uint32_t>();
   const Instruction* evaluated = !scaled.empty() ? find_store(get_variable(scaled[0]), lit->begin) : nullptr;
   if (!evaluated)
      return std::nullopt;

   // Its terms, the last first: x, z, y
   constexpr std::array<uint32_t, 3> COMPONENTS = {0, 2, 1}, OPERATIONS = {OP_F_SUB, OP_F_ADD, OP_F_SUB};
   std::array<uint32_t, 3> slopes;
   uint32_t rest = evaluated->operands[1], surface = 0, normal_member = 0;
   for (size_t i = 0; i < slopes.size(); i++)
   {
      const std::span<const uint32_t> term = module->Find(rest, OPERATIONS[i], 2);
      const std::span<const uint32_t> slope = !term.empty() ? module->Find(term[1], OP_VECTOR_TIMES_SCALAR, 2) : std::span<const uint32_t>();
      const std::span<const uint32_t> address = !slope.empty() ? module->Find(get_variable(slope[1]), OP_ACCESS_CHAIN, 3) : std::span<const uint32_t>();
      if (address.empty() || !module->IsConstant(address[2], COMPONENTS[i]) || (i > 0 && (address[0] != surface || address[1] != normal_member)))
         return std::nullopt;
      surface = address[0];
      normal_member = address[1];
      slopes[i] = slope[0];
      rest = term[0];
   }

   // "abs(dot(view, normal))", then "1 - smoothness"
   const auto get_member = [&](uint32_t value) {
      const std::span<const uint32_t> address = module->Find(get_variable(value), OP_ACCESS_CHAIN, 2);
      return !address.empty() && address[0] == surface ? address[1] : 0;
   };
   uint32_t normal = 0, smoothness = 0;
   for (const Instruction& instruction : module->code)
   {
      if (instruction.begin < lit->begin || instruction.begin > product->begin)
         continue;
      if (instruction.op == OP_LABEL)
         return std::nullopt; // Not all in one block
      if (instruction.op == OP_DOT && normal == 0 && get_member(instruction.operands[2]) != 0 && get_member(instruction.operands[3]) == normal_member)
         normal = instruction.operands[3];
      else if (instruction.op == OP_F_SUB && normal != 0 && smoothness == 0 && module->IsNumber(instruction.operands[2], 1.f) && get_member(instruction.operands[3]) != 0)
         smoothness = instruction.operands[3];
   }
   if (smoothness == 0)
      return std::nullopt;

   Patch patch = {.words = std::vector<uint32_t>(words.begin(), words.begin() + module->first_function), .bound = words[BOUND_WORD]};
   std::vector<uint32_t>& patched = patch.words;
   patched.reserve(words.size() + 256);
   const Mark mark = AddMark(&patch, *module, RAY_CHANGE_AMBIENT);
   const uint32_t zero = patch.AddConstant(module->float_type, 0), one = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(1.f));
   const uint32_t gloss = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(0.8f)), minus_two = patch.AddConstant(module->float_type, std::bit_cast<uint32_t>(-2.f));
   patched.insert(patched.end(), words.begin() + module->first_function, words.begin() + product->begin);
   const uint32_t is_marked = TestMark(&patch, *module, mark, view->operands[0], view->operands[2]);
   const auto add = [&](uint32_t op, uint32_t type, std::initializer_list<uint32_t> operands) {
      const uint32_t result = patch.bound++;
      Append(patched, op, {type, result}, std::vector(operands));
      return result;
   };
   const uint32_t float_type = module->float_type, float3_type = module->float3_type, extended = module->extended;

   // "alpha = (1 - 0.8 * smoothness)^4, s = 1 - alpha, weight = s * (sqrt(s) + alpha)", 0 without the mark
   const uint32_t size = add(OP_EXT_INST, float_type, {extended, FABS, smoothness}); // As the game's lights take it
   const uint32_t smooth = add(OP_EXT_INST, float_type, {extended, FCLAMP, size, zero, one});
   const uint32_t rough = add(OP_F_SUB, float_type, {one, add(OP_F_MUL, float_type, {smooth, gloss})}), square = add(OP_F_MUL, float_type, {rough, rough});
   const uint32_t alpha = add(OP_F_MUL, float_type, {square, square}), rest_of_alpha = add(OP_F_SUB, float_type, {one, alpha});
   const uint32_t root = add(OP_EXT_INST, float_type, {extended, SQRT, rest_of_alpha});
   const uint32_t share = add(OP_F_MUL, float_type, {rest_of_alpha, add(OP_F_ADD, float_type, {root, alpha})});
   const uint32_t weight = add(OP_SELECT, float_type, {is_marked, share, zero}), weights = add(OP_COMPOSITE_CONSTRUCT, float3_type, {weight, weight, weight});

   // "ray - 2 * min(dot(ray, normal), 0) * normal": a normal that faces away from the ray, which a normal map can give, mirrors nothing below the surface
   const uint32_t ray = add(OP_LOAD, float3_type, {module->ray_direction});
   const uint32_t facing = add(OP_EXT_INST, float_type, {extended, FMIN, add(OP_DOT, float_type, {ray, normal}), zero});
   const uint32_t mirrored = add(OP_F_ADD, float3_type, {ray, add(OP_VECTOR_TIMES_SCALAR, float3_type, {normal, add(OP_F_MUL, float_type, {facing, minus_two})})});

   // Its length counts here, and without the mark it's the normal as it is
   const uint32_t mixed = add(OP_EXT_INST, float3_type, {extended, FMIX, normal, mirrored, weights});
   const uint32_t inverse_length = add(OP_EXT_INST, float_type, {extended, INVERSE_SQRT, add(OP_DOT, float_type, {mixed, mixed})});
   const uint32_t direction = add(OP_VECTOR_TIMES_SCALAR, float3_type, {mixed, add(OP_SELECT, float_type, {is_marked, inverse_length, one})});
   uint32_t value = rest; // The constant
   for (size_t i = slopes.size(); i-- > 0;)
   {
      const uint32_t component = add(OP_COMPOSITE_EXTRACT, float_type, {direction, COMPONENTS[i]});
      value = add(OPERATIONS[i], float3_type, {value, add(OP_VECTOR_TIMES_SCALAR, float3_type, {slopes[i], component})});
   }
   const uint32_t specular = add(OP_EXT_INST, float3_type, {extended, FMAX, add(OP_VECTOR_TIMES_SCALAR, float3_type, {value, scaled[1]}), clamped[3]});
   Append(patched, OP_F_MUL, {product->operands[0], product->operands[1], specular, product->operands[3]});
   patched.insert(patched.end(), words.begin() + product->GetEnd(), words.end());
   patched[BOUND_WORD] = patch.bound;
   return patched;
}
} // namespace Youngblood
