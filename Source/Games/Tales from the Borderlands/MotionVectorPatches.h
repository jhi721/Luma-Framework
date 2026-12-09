#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

#include "..\..\External\WDK\includes\d3d11TokenizedProgramFormat.hpp"
#include "..\..\Core\includes\motion_vector_patch.h"
#include "..\..\Core\includes\scene_motion_vectors.h"

// The game's rows for Core's DXBC motion vector patch (described in "motion_vector_patch.h"; dgVoodoo's registers in
// "MotionVectorPatch::DgVoodoo") and its "SceneMotionVectors" config. Telltale's vertex constant buffers (BufferCamera, BufferObject, ...)
// start at registers that move per shader (BufferCamera at c0, c16, c28, c36, c192, c220, c228 and 19 more across
// the game's shaders), so each shader's camera is found in its bytecode ("FindShaderMatrices").
namespace MotionVectorPatches
{
   using MotionVectorPatch::DgVoodoo::object_row_offset;
   using SceneMotionVectors::object_slot;
   using SceneMotionVectors::reactive_slot;

   constexpr MotionVectorPatch::Layout layout = MotionVectorPatch::DgVoodoo::MakeLayout();
   // No fixed rows (see above)
   constexpr std::array<SceneMotionVectors::Camera, 0> cameras = {};
   constexpr std::array<SceneMotionVectors::TieBreakRow, 0> tie_break_rows = {};
   // The frame camera (BufferCamera's sViewProjectionMatrix, D3D9 "mul(position, matrix)": row vectors), kept at the scene opaque and
   // skinned prepass shaders' row (c0) whatever row the shader that gave it read it from
   constexpr SceneMotionVectors::Camera frame_camera = {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = object_row_offset, .row_vectors = true};

   // A vertex shader's vc4 matrices (immediately indexed rows only: bone palettes are relatively indexed)
   struct ShaderMatrices
   {
      // The 4x4 ones it multiplies a vector by (row vectors), each with the instruction completing it: a "mul" of a whole row by one
      // broadcast component, then "mad"s or "add"s of the next rows onto it, rows N to N+3 in any order (dgVoodoo's "mul r2, r2.yyyy,
      // cb4[21]; mad r2, r3.xxxx, cb4[20], r2; mad ... cb4[22] ...; add r1, r2, cb4[23]", the components coming from different temps)
      std::map<uint32_t, size_t> registers;
      // The rows a "dp3"/"dp4" takes with a vertex input (a 3x4 column vector world matrix's: "dp3 r, v0.xyz, cb4[N].xyz")
      std::set<uint32_t> input_dot_rows;
      // The bases of the relatively indexed arrays ("cb4[r0.x + N]": a bone palette, instance matrices)
      std::set<uint32_t> relative_bases;
   };
   // Empty if the bytecode can't be read
   inline ShaderMatrices ReadShaderMatrices(const uint8_t* code, size_t size)
   {
      ShaderMatrices matrices;
      std::map<uint32_t, size_t>& registers = matrices.registers;
      std::vector<DXBC::Chunk> chunks;
      if (!DXBC::ReadChunks(code, size, &chunks))
         return matrices;
      const DXBC::Chunk* const program = DXBC::FindChunk(&chunks, DXBC::FourCC("SHEX"), DXBC::FourCC("SHDR"));
      std::vector<uint32_t> tokens;
      std::vector<DXBC::Instruction> instructions;
      size_t first_body = 0;
      if (!program || !DXBC::ReadProgram(*program, &tokens, &instructions, &first_body))
         return matrices;

      // Per temp: the rows summed into it, until it's overwritten or continued in another sum. A final sum of exactly rows N to N+3 is a
      // matrix (spherical harmonics sum 9 rows the same way).
      struct Sum
      {
         std::vector<uint32_t> rows;
         size_t completion = 0;
         uint32_t mask = 0; // Its components
         bool extended = false;
      };
      std::unordered_map<uint32_t, Sum> sums;
      const auto finish = [&](const Sum& sum)
      {
         if (sum.extended || sum.rows.size() != 4)
            return;
         const auto [first, last] = std::ranges::minmax(sum.rows);
         std::vector<uint32_t> sorted = sum.rows;
         std::ranges::sort(sorted);
         if (first >= object_row_offset && last == first + 3 && std::ranges::adjacent_find(sorted) == sorted.end())
         {
            registers.try_emplace(first, sum.completion);
         }
      };
      struct Operand
      {
         uint32_t token;
         size_t index_position;
      };
      std::vector<Operand> operands;
      for (size_t i = first_body; i < instructions.size(); i++)
      {
         const DXBC::Instruction& instruction = instructions[i];
         operands.clear();
         if (!DXBC::WalkOperands(tokens, instruction, [&](size_t token_position, size_t index_position)
                {
                   operands.push_back({.token = tokens[token_position], .index_position = index_position});
                   return true; }))
            return {};
         for (const Operand& operand : operands)
         {
            if (DECODE_D3D10_SB_OPERAND_TYPE(operand.token) == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER && operand.index_position != DXBC::no_index &&
                tokens[operand.index_position] == object_slot && DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(operand.token) == D3D10_SB_OPERAND_INDEX_2D &&
                DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, operand.token) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE)
            {
               matrices.relative_bases.insert(tokens[operand.index_position + 1]);
            }
         }
         // One component replicated (".yyyy")
         const auto replicated = [&](const Operand& operand)
         {
            for (uint32_t c = 1; c < 4; c++)
            {
               if (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(operand.token, c) != DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(operand.token, 0))
                  return false;
            }
            return true;
         };
         // An immediately indexed vc4 row
         const auto row_of = [&](const Operand& operand, bool whole) -> std::optional<uint32_t>
         {
            const uint32_t token = operand.token;
            const bool immediate = DECODE_D3D10_SB_OPERAND_TYPE(token) == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER && operand.index_position != DXBC::no_index &&
                                   tokens[operand.index_position] == object_slot && DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(token) == D3D10_SB_OPERAND_INDEX_2D &&
                                   DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, token) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32;
            // Not one component replicated (dgVoodoo swizzles a row to the written components: "mad r10.xyw, r10.xxxx, cb4[34].xyzz, ...")
            const bool whole_row = DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(token) == D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE && !replicated(operand) &&
                                   !DECODE_IS_D3D10_SB_OPERAND_EXTENDED(token);
            if (!immediate || (whole && !whole_row))
               return std::nullopt;
            return tokens[operand.index_position + 1];
         };
         if ((instruction.opcode == D3D10_SB_OPCODE_DP3 || instruction.opcode == D3D10_SB_OPCODE_DP4) && operands.size() == 3)
         {
            for (uint32_t k = 1; k <= 2; k++)
            {
               const std::optional<uint32_t> row = row_of(operands[k], false);
               if (row && DECODE_D3D10_SB_OPERAND_TYPE(operands[3 - k].token) == D3D10_SB_OPERAND_TYPE_INPUT)
               {
                  matrices.input_dot_rows.insert(*row);
               }
            }
         }
         if (operands.empty() || DECODE_D3D10_SB_OPERAND_TYPE(operands[0].token) != D3D10_SB_OPERAND_TYPE_TEMP || operands[0].index_position == DXBC::no_index ||
             DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(operands[0].token) != D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE)
            continue;
         const uint32_t destination = tokens[operands[0].index_position];

         const auto is_register = [&](const Operand& operand, bool broadcast)
         {
            const D3D10_SB_OPERAND_TYPE type = DECODE_D3D10_SB_OPERAND_TYPE(operand.token);
            if ((type != D3D10_SB_OPERAND_TYPE_TEMP && type != D3D10_SB_OPERAND_TYPE_INPUT) || operand.index_position == DXBC::no_index)
               return false;
            if (!broadcast)
               return true;
            switch (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(operand.token))
            {
            case D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE:
               return true;
            case D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE:
               return replicated(operand);
            default:
               return false;
            }
         };
         // The sum this one continues: a temp's sum (no longer final), or none (an input, or a temp holding no sum)
         const auto sum_of = [&](const Operand& operand)
         {
            if (DECODE_D3D10_SB_OPERAND_TYPE(operand.token) != D3D10_SB_OPERAND_TYPE_TEMP)
               return Sum{};
            const auto found = sums.find(tokens[operand.index_position]);
            if (found == sums.end())
               return Sum{};
            found->second.extended = true;
            return Sum{.rows = found->second.rows};
         };

         // A whole row times a broadcast register, in either of the first two sources (MUL, MAD)
         const auto broadcast_row = [&]() -> std::optional<uint32_t>
         {
            for (uint32_t k = 1; k <= 2; k++)
            {
               if (is_register(operands[3 - k], true))
               {
                  if (const std::optional<uint32_t> row = row_of(operands[k], true))
                     return row;
               }
            }
            return std::nullopt;
         };

         // The source operands must be exactly these (a relative index operand is visited before its own operand, adding one)
         std::optional<uint32_t> row;
         Sum sum;
         switch (instruction.opcode)
         {
         case D3D10_SB_OPCODE_MUL:
            if (operands.size() == 3)
            {
               row = broadcast_row();
            }
            break;
         case D3D10_SB_OPCODE_MAD:
            if (operands.size() == 4 && is_register(operands[3], false))
            {
               row = broadcast_row();
               if (row)
               {
                  sum = sum_of(operands[3]);
               }
            }
            break;
         case D3D10_SB_OPCODE_ADD:
            if (operands.size() == 3)
            {
               for (uint32_t k = 1; k <= 2 && !row; k++)
               {
                  if (is_register(operands[3 - k], false))
                  {
                     row = row_of(operands[k], true);
                     if (row)
                     {
                        sum = sum_of(operands[3 - k]);
                     }
                  }
               }
            }
            break;
         default:
            break;
         }
         const uint32_t mask = DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(operands[0].token) >> 4;
         if (row)
         {
            sum.rows.push_back(*row);
            sum.completion = i;
            sum.mask = mask;
         }
         // The destination's previous sum ends here, unless other components were written (read first: a "mad" may extend its own
         // destination)
         if (const auto previous = sums.find(destination); previous != sums.end() && (row || (previous->second.mask & mask)))
         {
            finish(previous->second);
            sums.erase(previous);
         }
         if (row)
         {
            sums[destination] = std::move(sum);
         }
      }
      for (const auto& [temp, sum] : sums)
      {
         finish(sum);
      }
      return matrices;
   }

   // "SceneMotionVectors"' "FindShaderMatrices": the vertex shader's view projection (BufferCamera's sViewProjectionMatrix) among its
   // matrices ("ReadShaderMatrices"), the one whose 4 rows feed SV_Position (not sPrevViewProjectionMatrix, 22 rows after it). Of two,
   // the view projection is the one completed last (it multiplies the other's result), or 10 rows before it when the two are
   // BufferCamera's projection and view. The tie-break is the world matrix (BufferObject's 3x4, column vectors), the lowest 3
   // consecutive rows dotted with a vertex input that feed SV_Position, else the lowest relatively indexed base (bone palettes,
   // instance matrices); row 0 (none) for particles.
   // False without a view projection (screen space passes) or with more than two placing matrices.
   inline bool FindShaderMatrices(const uint8_t* code, size_t size, SceneMotionVectors::Camera* camera, SceneMotionVectors::TieBreakRow* tie_break)
   {
      const ShaderMatrices matrices = ReadShaderMatrices(code, size);
      DXBC::PositionConstantDependencies position;
      if (matrices.registers.empty() || !DXBC::GetPositionConstantDependencies(code, size, object_slot, &position))
         return false;
      const auto feeds_position = [&](uint32_t row, uint32_t rows)
      {
         for (uint32_t k = 0; k < rows; k++)
         {
            if (row + k >= DXBC::PositionConstantDependencies::max_rows || !position.rows.test(row + k))
               return false;
         }
         return true;
      };
      std::vector<std::pair<size_t, uint32_t>> placing; // Completion and row
      for (const auto& [row, completion] : matrices.registers)
      {
         if (feeds_position(row, 4))
         {
            placing.emplace_back(completion, row);
         }
      }
      if (placing.empty() || placing.size() > 2)
         return false;
      uint32_t camera_row = (std::ranges::max)(placing).second;
      // Camera space shaders (particles) multiply by BufferCamera's view (row 14) and then its projection (row 10) instead: the view
      // projection is uploaded with them anyway (the buffer's rows from its start to the highest one read)
      constexpr uint32_t projection_row = 10;
      constexpr uint32_t view_row = 14;
      if (placing.size() == 2 && (std::ranges::min)(placing).second == camera_row + view_row - projection_row)
      {
         if (camera_row < object_row_offset + projection_row)
            return false;
         camera_row -= projection_row;
      }
      uint32_t world_row = 0;
      for (const uint32_t row : matrices.input_dot_rows)
      {
         if (matrices.input_dot_rows.contains(row + 1) && matrices.input_dot_rows.contains(row + 2) && feeds_position(row, 3))
         {
            world_row = row;
            break;
         }
      }
      *camera = {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = camera_row, .row_vectors = true};
      // Without a world matrix, a bone palette's (or instance array's) first row, so those draws match last frame's and keep their
      // animation; row 0 would leave them camera motion only
      if (world_row == 0 && !matrices.relative_bases.empty())
      {
         *tie_break = {.row = *matrices.relative_bases.begin(), .relative = true};
      }
      else
      {
         *tie_break = {.row = world_row};
      }
      return true;
   }
} // namespace MotionVectorPatches
