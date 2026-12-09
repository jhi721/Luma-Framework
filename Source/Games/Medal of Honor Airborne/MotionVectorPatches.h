#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include "..\..\External\WDK\includes\d3d11TokenizedProgramFormat.hpp"
#include "..\..\Core\includes\motion_vector_patch.h"
#include "..\..\Core\includes\scene_motion_vectors.h"

// The game's slots for Core's DXBC motion vector patch (described in "motion_vector_patch.h"; dgVoodoo's registers in
// "MotionVectorPatch::DgVoodoo") and its "SceneMotionVectors" config, as in Mass Effect 2007 (same wrapper). The second vertex shader
// run reads the previous frame's per-draw constants (vc4) from another slot.
namespace MotionVectorPatches
{
   // The D3D9 compiler places each shader's parameters itself (cooked CTAB census, NOTES_DLAA.md "Shader cache and VS constants"):
   // ViewProjectionMatrix and LocalToWorld sit at c4/c0 (static meshes), c229/c225 (GPU skin), c13/c5, c17/c5 (terrain, decals) and
   // more. So no row filters the vertex shaders (unlike Mass Effect 2007's "view_projection_row") and no fixed row holds the camera:
   // each shader's matrices are found in its bytecode ("FindShaderMatrices"). Row vector matrices (UE3's). No translated vertex
   // shader declares a resource; every dumped scene pixel shader writes o0 only.
   using MotionVectorPatch::DgVoodoo::object_row_offset;
   using SceneMotionVectors::object_slot;
   using SceneMotionVectors::reactive_slot;

   constexpr MotionVectorPatch::Layout layout = MotionVectorPatch::DgVoodoo::MakeLayout();
   // No fixed rows (see above)
   constexpr std::array<SceneMotionVectors::Camera, 0> cameras = {};
   constexpr std::array<SceneMotionVectors::TieBreakRow, 0> tie_break_rows = {};
   // The frame's camera, kept at the static meshes' view projection row (c4) whatever row the shader that gave it read it from
   constexpr SceneMotionVectors::Camera frame_camera = {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = object_row_offset + 4, .row_vectors = true};

   // The D3D9 registers (vc4 row - "object_row_offset") of the 4x4 matrices the vertex shader multiplies a vector by: rows N to N+3
   // each times component x, y, z, w of one register, by immediate index (the translated "mul r1, v0.yyyy, cb4[N+1]; mad ...
   // cb4[N], v0.xxxx; ..."). Relatively indexed rows (bone palettes) don't count, nor does a skinned shader's LocalToWorld (its
   // translation row is added, not multiplied). Each with the instruction completing its first multiply; empty if the bytecode
   // can't be read.
   inline std::map<uint32_t, size_t> MatrixRegisters(const uint8_t* code, size_t size)
   {
      std::map<uint32_t, size_t> registers;
      std::vector<DXBC::Chunk> chunks;
      if (!DXBC::ReadChunks(code, size, &chunks))
         return registers;
      const DXBC::Chunk* const program = DXBC::FindChunk(&chunks, DXBC::FourCC("SHEX"), DXBC::FourCC("SHDR"));
      std::vector<uint32_t> tokens;
      std::vector<DXBC::Instruction> instructions;
      size_t first_body;
      if (!program || !DXBC::ReadProgram(*program, &tokens, &instructions, &first_body))
         return registers;

      // Per broadcast register (type and index): the rows multiplied by each of its components (row * 4 + component), with the
      // instruction of their first product
      std::map<uint64_t, std::map<uint32_t, size_t>> products;
      for (size_t i = first_body; i < instructions.size(); i++)
      {
         const DXBC::Instruction& instruction = instructions[i];
         if (instruction.opcode != D3D10_SB_OPCODE_MUL && instruction.opcode != D3D10_SB_OPCODE_MAD)
            continue;
         uint32_t row = UINT32_MAX;
         uint64_t broadcast = UINT64_MAX;
         uint32_t component = 0;
         bool destination = true, single = true;
         DXBC::WalkOperands(tokens, instruction, [&](size_t token_position, size_t index_position)
            {
               const uint32_t token = tokens[token_position];
               if (std::exchange(destination, false))
                  return true;
               const D3D10_SB_OPERAND_TYPE type = DECODE_D3D10_SB_OPERAND_TYPE(token);
               if (type == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER)
               {
                  const bool immediate = DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(token) == D3D10_SB_OPERAND_INDEX_2D && DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, token) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32;
                  if (immediate && index_position != DXBC::no_index && tokens[index_position] == object_slot && row == UINT32_MAX)
                  {
                     row = tokens[index_position + 1];
                  }
                  else
                  {
                     single = false;
                  }
                  return true;
               }
               if ((type != D3D10_SB_OPERAND_TYPE_TEMP && type != D3D10_SB_OPERAND_TYPE_INPUT) || index_position == DXBC::no_index ||
                   DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(token) != D3D10_SB_OPERAND_4_COMPONENT)
                  return true;
               // One component, replicated (".yyyy") or selected
               uint32_t selected = 0;
               switch (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(token))
               {
               case D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE:
                  selected = DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(token);
                  break;
               case D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE:
                  selected = DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(token, 0);
                  for (uint32_t c = 1; c < 4; c++)
                  {
                     if (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(token, c) != selected)
                        return true;
                  }
                  break;
               default:
                  return true;
               }
               if (broadcast != UINT64_MAX)
               {
                  single = false;
               }
               broadcast = (uint64_t(type) << 32) | tokens[index_position];
               component = selected;
               return true; });
         if (single && row != UINT32_MAX && broadcast != UINT64_MAX && row >= object_row_offset)
         {
            products[broadcast].try_emplace(row * 4 + component, i);
         }
      }
      for (const auto& [broadcast, rows] : products)
      {
         for (const auto& [first, first_instruction] : rows)
         {
            if (first % 4 != 0)
               continue;
            size_t completion = first_instruction;
            bool matrix = true;
            for (uint32_t k = 1; k < 4 && matrix; k++)
            {
               const auto product = rows.find(first + k * 4 + k);
               matrix = product != rows.end();
               if (matrix)
               {
                  completion = (std::max)(completion, product->second);
               }
            }
            if (matrix)
            {
               auto& completion_min = registers.try_emplace(first / 4 - object_row_offset, completion).first->second;
               completion_min = (std::min)(completion_min, completion);
            }
         }
      }
      return registers;
   }

   // "SceneMotionVectors"' "FindShaderMatrices": the vertex shader's view projection and LocalToWorld among its matrices
   // ("MatrixRegisters"). The ones placing the vertex have all 4 rows feeding SV_Position (not PrevViewProjectionMatrix,
   // PreviousLocalToWorld, WorldToDecal, a shadow matrix, the fog's rows): of two, the view projection is the one completed last (it
   // multiplies LocalToWorld's result; dgVoodoo copies the input position to a temp first, so the operand type can't tell them apart).
   // Without a placing LocalToWorld, the tie-break is the 4 rows before the lowest matrix (a GPU skin shader adds its LocalToWorld's
   // translation instead of multiplying it, at c225: before the c229 view projection, or before the velocity variants' c229
   // PrevViewProjectionMatrix and c233 view projection). False without a view projection (screen space and fixed function shaders)
   // or with more than two placing matrices.
   // Offline over every dumped vertex shader it finds the matrix whose product SV_Position is wherever there is one (NOTES_DLAA.md);
   // a shadow projection gets its ProjectionMatrix, a font its ortho Transform (refused as the frame camera, "AcceptFrameCamera").
   inline bool FindShaderMatrices(const uint8_t* code, size_t size, SceneMotionVectors::Camera* camera, SceneMotionVectors::TieBreakRow* tie_break)
   {
      const std::map<uint32_t, size_t> registers = MatrixRegisters(code, size);
      DXBC::PositionConstantDependencies position;
      if (registers.empty() || !DXBC::GetPositionConstantDependencies(code, size, object_slot, &position))
         return false;
      struct Placing
      {
         size_t completion;
         uint32_t reg;
         auto operator<=>(const Placing&) const = default;
      };
      std::vector<Placing> placing;
      for (const auto& [reg, completion] : registers)
      {
         const uint32_t row = reg + object_row_offset;
         if (row + 3 < DXBC::PositionConstantDependencies::max_rows && position.rows.test(row) && position.rows.test(row + 1) && position.rows.test(row + 2) && position.rows.test(row + 3))
         {
            placing.push_back({.completion = completion, .reg = reg});
         }
      }
      if (placing.empty() || placing.size() > 2)
         return false;
      std::ranges::sort(placing);
      const auto& [lowest, lowest_completion] = *registers.begin();
      uint32_t world_row = 0;
      if (placing.size() == 2)
      {
         world_row = placing.front().reg + object_row_offset;
      }
      else if (lowest >= 4)
      {
         world_row = lowest - 4 + object_row_offset;
      }
      *camera = {.type = SceneMotionVectors::CameraType::VIEW_PROJECTION, .row = placing.back().reg + object_row_offset, .row_vectors = true};
      *tie_break = {.row = world_row, .row_vectors = true};
      return true;
   }
} // namespace MotionVectorPatches
