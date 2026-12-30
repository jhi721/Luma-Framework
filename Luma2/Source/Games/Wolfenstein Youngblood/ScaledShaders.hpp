#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "SceneShaders.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"

// The game's pixel shaders that count in pixels of the output, or read an image as if the scene filled it, in a scene below the output's size
namespace Youngblood {
// The depth of field's: they read the water's depth, which the scene fills, with the scene's part of its own targets
constexpr std::array<uint32_t, 3> WATER_DEPTH_READERS = {0x3A85DD2C, 0xC07F3F8C, 0xF2C83504}; // In all sets
constexpr std::array<uint32_t, 0> LASER_RETICLES = {}; // Wolfenstein II's: this game has no such shader, nor the electric highlight
// They read the scene's blurred copy, which the scene fills at any scale, with their place in the scene's targets
constexpr std::array<uint32_t, 2> RAINDROPS = {0x76042F48, 0x4BD29977};
// They distort the last frame, of which the scene fills only its part, by a pattern and an offset in the targets' UV
constexpr std::array<uint32_t, 4> SPECTRES = {0x0458F987, 0x33D2DA49, 0xA7D74A66, 0xB06029BB};

constexpr bool MayCountPixels(uint32_t hash)
{
   return DrawsToScene(hash) || std::ranges::contains(WATER_DEPTH_READERS, hash) || std::ranges::contains(LASER_RETICLES, hash);
}

// None if there is nothing to change. The result is the same as before at 100%.
// - The textures' pages are asked for from a grid of 160x90 pixels over the output: over the scene, or half of it asks for nothing at 50%
// - The raindrops' reflection, over the scene's part of the blurred copy
// - The spectre's distortion, as large as at 100%, and its last frame, up to the scene's edge. The scene's mips next to it are filled whole.
// - The electric highlight (gl_FragCoord * 1.5) and the laser reticle have patterns in pixels: of the output, as large as at 100%
// The view constants have 1 / scene and 1 / target in one vector (fragmentpositiontoviewtexture), at a place that differs by the shader.
inline std::optional<std::vector<uint32_t>> PatchScaledShader(std::span<const uint32_t> words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   constexpr uint32_t OP_SAMPLED_IMAGE = 86, OP_IMAGE_SAMPLE_EXPLICIT_LOD = 88, OP_CONVERT_F_TO_U = 109, OP_VECTOR_TIMES_SCALAR = 142;
   constexpr uint32_t F_MIN = 37, STEP = 48; // Of GLSL.std.450
   constexpr uint32_t FRAG_COORD = 15, WATER_DEPTH_BINDING = 3, RAINDROP_DEPTH_BINDING = 2;
   constexpr std::pair<uint32_t, uint32_t> XY = {0, 1}, ZW = {2, 3};

   struct Member // Of the view constants
   {
      uint32_t pointer_type = 0, variable = 0, index = 0, vector_type = 0;
   };

   struct Shuffle
   {
      uint32_t source = 0;
      std::pair<uint32_t, uint32_t> components;
   };

   if (words.size() <= HEADER_WORDS)
      return std::nullopt;
   std::vector<Instruction> instructions;
   std::unordered_map<uint32_t, uint32_t> constants, sources, bindings, sets; // By id. Sources: what a load, or an image with its sampler, is from
   std::unordered_map<uint32_t, Member> members;
   std::unordered_map<uint32_t, Shuffle> shuffles;
   std::unordered_map<uint32_t, uint32_t> scaled_positions; // The highlight's: the pixel's position times a number
   uint32_t position = 0, grid = 0, float2_type = 0;
   uint32_t extended = 0, one = 0, half = 0; // GLSL.std.450, and constants of two floats
   uint32_t texture_position = 0, texture_position_variable = 0; // The first position times to_texture
   std::optional<Member> to_texture, resolution_scale;
   size_t reticle_begin = 0;
   const auto find = [](const auto& map, uint32_t id) {
      const auto it = map.find(id);
      return it != map.end() ? std::optional(it->second) : std::nullopt;
   };
   const auto is_position = [&](uint32_t id) {
      const std::optional<Shuffle> shuffle = find(shuffles, id);
      return shuffle && shuffle->components == XY && position != 0 && find(sources, shuffle->source) == position;
   };
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         return std::nullopt;
      instructions.push_back(*instruction);
      at = instruction->GetEnd();
      const std::span<const uint32_t> operands = instruction->operands;
      switch (instruction->op)
      {
      case OP_EXT_INST_IMPORT:
         if (GetString(operands.subspan(1)) == "GLSL.std.450")
            extended = operands[0];
         break;
      case OP_DECORATE:
         if (operands.size() < 3)
            break;
         if (operands[1] == BUILT_IN && operands[2] == FRAG_COORD)
            position = operands[0];
         else if (operands[1] == BINDING)
            bindings[operands[0]] = operands[2];
         else if (operands[1] == DESCRIPTOR_SET)
            sets[operands[0]] = operands[2];
         break;
      case OP_CONSTANT:
         if (operands.size() == 3)
            constants[operands[1]] = operands[2];
         break;
      case OP_CONSTANT_COMPOSITE:
         if (operands.size() == 4 && find(constants, operands[2]) == std::bit_cast<uint32_t>(160.f) && find(constants, operands[3]) == std::bit_cast<uint32_t>(90.f))
            grid = operands[1];
         else if (operands.size() == 4 && operands[2] == operands[3] && find(constants, operands[2]) == std::bit_cast<uint32_t>(1.f))
            one = operands[1];
         else if (operands.size() == 4 && operands[2] == operands[3] && find(constants, operands[2]) == std::bit_cast<uint32_t>(0.5f))
            half = operands[1];
         break;
      case OP_LOAD:
         sources[operands[1]] = operands[2];
         if (const auto member = members.find(operands[2]); member != members.end())
            member->second.vector_type = operands[0];
         break;
      case OP_STORE:
         if (texture_position != 0 && operands[1] == texture_position)
            texture_position_variable = operands[0];
         break;
      case OP_SAMPLED_IMAGE:
         if (const std::optional<uint32_t> source = find(sources, operands[2]))
            sources[operands[1]] = *source;
         break;
      case OP_ACCESS_CHAIN:
         if (operands.size() == 4 && find(sets, operands[2]) == 0u && find(bindings, operands[2]) == 0u)
            members[operands[1]] = {.pointer_type = operands[0], .variable = operands[2], .index = operands[3]};
         break;
      case OP_VECTOR_SHUFFLE:
         if (operands.size() != 6)
            break;
         shuffles[operands[1]] = {.source = operands[2], .components = {operands[4], operands[5]}};
         // Its member is the first of those that read it, in the depth of field's
         if (const std::optional<uint32_t> source = find(sources, operands[2]); source && !resolution_scale)
         {
            if (const std::optional<Member> member = find(members, *source); member && find(constants, member->index) == 0u)
            {
               resolution_scale = member;
               float2_type = operands[0];
            }
         }
         break;
      case OP_VECTOR_TIMES_SCALAR:
         if (is_position(operands[2]))
            scaled_positions[operands[1]] = operands[3];
         break;
      case OP_CONVERT_F_TO_U:
         if (reticle_begin == 0 && is_position(operands[2]))
            reticle_begin = instruction->begin;
         break;
      case OP_F_MUL:
      {
         if (to_texture || (!is_position(operands[2]) && !scaled_positions.contains(operands[2])))
            break;
         const std::optional<Shuffle> factor = find(shuffles, operands[3]);
         const std::optional<uint32_t> source = factor && (factor->components == ZW || factor->components == XY) ? find(sources, factor->source) : std::nullopt;
         if (const std::optional<Member> member = source ? find(members, *source) : std::nullopt)
         {
            to_texture = member;
            float2_type = operands[0];
            texture_position = operands[1];
         }
         break;
      }
      default: break;
      }
   }

   const bool reads_water_depth = std::ranges::contains(WATER_DEPTH_READERS, hash);
   const bool is_raindrop = texture_position_variable != 0 && std::ranges::contains(RAINDROPS, hash);
   const bool is_spectre = texture_position_variable != 0 && extended != 0 && one != 0 && half != 0 && std::ranges::contains(SPECTRES, hash);
   const bool is_reticle = reticle_begin != 0 && std::ranges::contains(LASER_RETICLES, hash);
   const std::optional<Member>& member = reads_water_depth ? resolution_scale : to_texture;
   if (!member)
      return std::nullopt;

   uint32_t bound = words[BOUND_WORD];
   bool changed = false;
   std::vector<uint32_t> patched(words.begin(), words.begin() + HEADER_WORDS);
   patched.reserve(words.size() + 256);
   // Output / scene: 1 / scale, or (1 / scene) / (1 / target)
   const auto append_factor = [&] {
      const uint32_t pointer = bound++, vector = bound++, target = bound++;
      Append(patched, OP_ACCESS_CHAIN, {member->pointer_type, pointer, member->variable, member->index});
      Append(patched, OP_LOAD, {member->vector_type, vector, pointer});
      Append(patched, OP_VECTOR_SHUFFLE, {float2_type, target, vector, vector, ZW.first, ZW.second});
      if (reads_water_depth)
         return target;
      const uint32_t scene = bound++, factor = bound++;
      Append(patched, OP_VECTOR_SHUFFLE, {float2_type, scene, vector, vector, XY.first, XY.second});
      Append(patched, OP_F_DIV, {float2_type, factor, scene, target});
      return factor;
   };
   const auto append_scaled = [&](uint32_t value, uint32_t result) {
      const uint32_t factor = append_factor();
      Append(patched, OP_F_MUL, {float2_type, result, value, factor});
      changed = true;
   };
   // The sum of the pixel's place in the targets and the spectre's offset, half a texel inside of the scene. At 100% nothing limits it, as before.
   const auto append_last_frame_position = [&](const Instruction& sum) {
      const uint32_t factor = append_factor(), pointer = bound++, vector = bound++, target = bound++;
      const uint32_t offset = bound++, moved = bound++, scale = bound++, half_texel = bound++, edge = bound++, unlimited = bound++, limit = bound++;
      Append(patched, OP_ACCESS_CHAIN, {member->pointer_type, pointer, member->variable, member->index});
      Append(patched, OP_LOAD, {member->vector_type, vector, pointer});
      Append(patched, OP_VECTOR_SHUFFLE, {float2_type, target, vector, vector, ZW.first, ZW.second});
      Append(patched, OP_F_DIV, {float2_type, offset, sum.operands[3], factor});
      Append(patched, OP_F_ADD, {float2_type, moved, sum.operands[2], offset});
      Append(patched, OP_F_DIV, {float2_type, scale, one, factor});
      Append(patched, OP_F_MUL, {float2_type, half_texel, half, target});
      Append(patched, OP_F_SUB, {float2_type, edge, scale, half_texel});
      Append(patched, OP_EXT_INST, {float2_type, unlimited, extended, STEP, one, scale});
      Append(patched, OP_F_ADD, {float2_type, limit, edge, unlimited});
      Append(patched, OP_EXT_INST, {float2_type, sum.operands[1], extended, F_MIN, moved, limit});
      changed = true;
   };
   // The reticle's from the pattern's first line on: before it, the position is the depth's
   const auto reticle_position = [&](const Instruction& instruction) {
      return is_reticle && instruction.op == OP_VECTOR_SHUFFLE && instruction.operands.size() == 6 && is_position(instruction.operands[1]) &&
         (instruction.begin > reticle_begin || instruction.operands[1] == words[reticle_begin + 3]);
   };
   bool in_function = false;
   for (const Instruction& instruction : instructions)
   {
      in_function |= instruction.op == OP_FUNCTION;
      const std::span<const uint32_t> operands = instruction.operands;
      std::vector<uint32_t> own(operands.begin(), operands.end());
      if (!in_function)
      {
         Append(patched, instruction.op, {}, own);
         continue;
      }
      const bool is_highlight = instruction.op == OP_VECTOR_TIMES_SCALAR && scaled_positions.contains(operands[1]) && find(constants, operands[3]) == std::bit_cast<uint32_t>(1.5f);
      if (!reads_water_depth && (is_highlight || reticle_position(instruction)))
      {
         const uint32_t value = bound++;
         own[1] = value;
         Append(patched, instruction.op, {}, own);
         append_scaled(value, operands[1]);
         continue;
      }
      if (is_spectre && instruction.op == OP_F_ADD && find(sources, operands[2]) == texture_position_variable)
      {
         if (sources.contains(operands[3])) // The offset, from its variable. The pattern's adds the time.
         {
            append_last_frame_position(instruction);
            continue;
         }
         own[2] = bound++;
         append_scaled(operands[2], own[2]);
      }
      else if (!reads_water_depth && grid != 0 && instruction.op == OP_STORE && operands[1] == grid)
      {
         own[1] = bound++;
         append_scaled(grid, own[1]);
      }
      else if (reads_water_depth && instruction.op == OP_IMAGE_SAMPLE_EXPLICIT_LOD && find(bindings, find(sources, operands[2]).value_or(0)) == WATER_DEPTH_BINDING)
      {
         own[3] = bound++;
         append_scaled(operands[3], own[3]);
      }
      Append(patched, instruction.op, {}, own);
      // Its position is the depth's first, then only the blurred scene's
      if (is_raindrop && instruction.op == OP_IMAGE_SAMPLE_EXPLICIT_LOD && find(bindings, find(sources, operands[2]).value_or(0)) == RAINDROP_DEPTH_BINDING)
      {
         const uint32_t value = bound++, scaled = bound++;
         Append(patched, OP_LOAD, {float2_type, value, texture_position_variable});
         append_scaled(value, scaled);
         Append(patched, OP_STORE, {texture_position_variable, scaled});
      }
   }
   if (!changed)
      return std::nullopt;
   patched[BOUND_WORD] = bound;
   return patched;
}
} // namespace Youngblood
