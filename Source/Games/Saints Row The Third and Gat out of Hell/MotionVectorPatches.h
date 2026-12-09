#pragma once

#include <bit>
#include <utility>

#include "..\..\Core\includes\motion_vector_patch.h"

// Motion vectors for a game that renders none, by patching whole DXBC containers (Core's "motion_vector_patch.h"), as in Saints Row IV
// (same engine and VS cbuffer layout: vc2 projTM@0, objTM@256, IR_World2View@352, vc3 Bone_weights; NOTES.md D-12).
// This file holds the game's slots and registers, and the sun shadow terms' jitter patch.
// Vertex shaders run twice: the second run reads the previous frame's per-draw constants (vc2: view projection, world matrix, tree
// wind; vc3: bone palette) and resources from other slots, and only its SV_Position is kept, as an extra output. The first run's
// SV_Position is also copied to an extra output, as outputs can't be read back.
// Pixel shaders write the UV space delta from the current to the previous position to an extra target.
namespace MotionVectorPatches
{
   // Per-draw constant buffers (vc2 object/camera, vc3 bones), and the slots of the previous frame's copies the second run reads.
   // Every other VS constant that moves vertices is per frame or per material (vc0, vc1, vc5, vc8: particles, impostors, rain).
   constexpr uint32_t object_slot = 2;
   constexpr std::pair<uint32_t, uint32_t> previous_slots[] = {{object_slot, 10}, {3, 11}};
   // The jitter buffer. c0.xy: the upscaler's projection jitter in NDC, added to SV_Position after its unjittered copy, so motion
   // vectors never contain it (see "PatchPositionJitterPixelShader" for its pixel shader use).
   constexpr uint32_t jitter_slot = 9;
   // The second run reads t0-t15 at t64-t79, bound to the current resources (no motion vector VS reads one that changes per frame)
   constexpr uint32_t resource_slots = 16;
   constexpr uint32_t previous_resources_slot = 64;
   // Past every register the game uses (vertex outputs end at o10, pixel inputs at v10), within SM4's 16 vertex outputs
   // (D3D10_VS_OUTPUT_REGISTER_COUNT)
   constexpr uint32_t current_position_register = 14;
   constexpr uint32_t previous_position_register = 15;
   // Past the game's targets (pixel shaders write at most SV_Target3), within SM4's 8
   constexpr uint32_t target_slot = 4;
   // FSR's and Luma TAA's masks, written by the blended forward draws ("MotionVectorPatch::PatchPixelShaderReactive"): past the
   // motion vector target (no game pixel shader writes o4 or above)
   constexpr uint32_t reactive_slot = 5;

   // For Core's patches ("motion_vector_patch.h")
   constexpr MotionVectorPatch::Layout layout = {object_slot, previous_slots, jitter_slot, resource_slots, previous_resources_slot,
      current_position_register, previous_position_register, target_slot};

   using namespace DXBC; // The container toolkit (Core's "dxbc.h")

   // A pixel shader that makes its screen UV from NDC itself, "mad rX.xy, rY.xyxx, l(0.5, -0.5, ..), l(0.5, 0.5, ..)", and goes on
   // rebuilding the position from that NDC (rY != rX: the sun shadow terms reprojecting the G-buffer depth) gets the jitter out of rY
   // after it, "mad rY.xy, cb9[0].xyxx, l(-1, ..), rY.xyxx": the depth was drawn jittered, so the point it holds sits at the pixel's
   // NDC minus the jitter, while the UV keeps reading the pixel's own texel.
   // Empty if nothing matched ("no position ndc", and "*no_match" set: not applicable rather than a failure) or unpatchable (e.g. no
   // constant buffer declaration to copy for the jitter buffer's).
   inline std::vector<uint8_t> PatchPositionJitterPixelShader(const uint8_t* code, size_t size, std::string* error, bool* no_match)
   {
      std::vector<Chunk> chunks;
      if (!ReadChunks(code, size, &chunks))
      {
         *error = "container";
         return {};
      }
      Chunk* const program = FindChunk(&chunks, FourCC("SHEX"), FourCC("SHDR"));
      if (!program)
      {
         *error = "chunks";
         return {};
      }
      std::vector<uint32_t> tokens;
      std::vector<Instruction> instructions;
      size_t first_body;
      if (!ReadProgram(*program, &tokens, &instructions, &first_body))
      {
         *error = "lengths";
         return {};
      }
      const size_t constant_buffer = FindLastDeclaration(instructions, first_body, {D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER});
      if (constant_buffer == first_body || instructions[constant_buffer].length != 4)
      {
         *error = "no constant buffer";
         return {};
      }
      for (size_t i = 0; i < first_body; i++)
      {
         if (instructions[i].opcode == D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER && tokens[instructions[i].begin + 2] == jitter_slot)
         {
            *error = "slot taken";
            return {};
         }
      }

      constexpr uint32_t immediate = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
      const auto is_ndc_to_uv = [&](const Instruction& instruction)
      {
         const uint32_t* t = tokens.data() + instruction.begin;
         return instruction.length == 15 && t[0] == Opcode(D3D10_SB_OPCODE_MAD, 15) &&
                t[1] == Destination(D3D10_SB_OPERAND_TYPE_TEMP, mask_xy) && t[3] == Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 0, 0) &&
                t[5] == immediate && t[6] == std::bit_cast<uint32_t>(0.5f) && t[7] == std::bit_cast<uint32_t>(-0.5f) &&
                t[10] == immediate && t[11] == std::bit_cast<uint32_t>(0.5f) && t[12] == std::bit_cast<uint32_t>(0.5f);
      };
      constexpr uint32_t cb9_xy = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(0, 1, 0, 0) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_2D) | ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32) | ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
      constexpr uint32_t mad = Opcode(D3D10_SB_OPCODE_MAD, 13);
      constexpr uint32_t minus_one = std::bit_cast<uint32_t>(-1.f);
      uint32_t unused_temp;
      std::vector<uint32_t> patched = CopyDeclarations(tokens, instructions, first_body, 0, &unused_temp, [&](size_t i)
         {
            std::vector<uint32_t> added;
            if (i == constant_buffer)
            {
               const Instruction& instruction = instructions[i];
               added.assign(tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
               added[0] &= ~D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN_MASK;
               added[2] = jitter_slot;
               added[3] = 1;
            }
            return added; });
      bool found = false;
      for (size_t i = first_body; i < instructions.size(); i++)
      {
         const Instruction& instruction = instructions[i];
         patched.insert(patched.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
         if (!is_ndc_to_uv(instruction))
            continue;
         const uint32_t uv = tokens[instruction.begin + 2], ndc = tokens[instruction.begin + 4];
         if (ndc == uv)
            continue;
         patched.insert(patched.end(), {mad, Destination(D3D10_SB_OPERAND_TYPE_TEMP, mask_xy), ndc, cb9_xy, jitter_slot, 0, immediate, minus_one, minus_one, minus_one, minus_one, Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 0, 0), ndc});
         found = true;
      }
      if (!found)
      {
         *no_match = true;
         *error = "no position ndc";
         return {};
      }
      WriteProgram(&patched, program);
      return WriteChunks(chunks);
   }
} // namespace MotionVectorPatches
