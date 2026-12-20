#pragma once

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include "..\..\Core\includes\dxbc.h"

namespace OutputClamp
{
   // The ps_1_x translations whose vanilla look depends on the clip at 1, as 2.87.x and 2.81.3 hash pairs. Found by
   // an offline scan: every ps_1_x whose color is scaled by 2 or 4 or thresholded before the tail, or blended over the destination.
   constexpr uint32_t KEEP_CLAMP_HASHES[] = {
      // brightpass_fx: the bloom source, luma threshold x4
      0x61CDDC46,
      0xE8A076ED,
      // contrast_fx: (color - 0.05) x2
      0x631B0782,
      0x3D468B17,
      // nvisionsimp_fx: edge difference x4 added to the scene
      0xAC41E55F,
      0x799E380A,
      // tonormal_fx: height differences x4 packed into a normal map (data)
      0xF2233D08,
      0xE86D2081,
      // envmap_all_b pass 1: lightmap x2 + vertex color drawn ZERO / SRCCOLOR (multiplies the scene)
      0xD1A8CAA2,
      0x56F10851,
   };

   // Restores the clamp the vanilla UNORM targets applied to a pixel shader's outputs before blending, which the fp16 mirrors drop.
   // o0's color is floored at 0, as its highlights above 1 are the HDR. Its alpha and the other targets (the depth of field CoC) are
   // saturated: alpha is the weight of the SRC_ALPHA / INV_SRC_ALPHA blend Aurora draws everything with, and above 1 it pushes the
   // color below 0. Outputs can't be read, so they are written to temps and clamped into the outputs before the final ret.
   // dgVoodoo ends every ps_1_x translation (and no ps_2_x/3_0 one) with "mov_sat o0.xyzw, rN.xyzw", the D3D9 ps_1_x output
   // clamp, which clips the highlights the fp16 mirrors keep. We drop its saturate (the floor still applies) unless "shader_hash",
   // the game shader's hash, is in "KEEP_CLAMP_HASHES".
   // Returns false if the program can't be patched.
   inline bool PatchOutputClamp(DXBC::Chunk* program, uint32_t shader_hash)
   {
      using namespace DXBC;
      std::vector<uint32_t> tokens;
      std::vector<Instruction> instructions;
      size_t first_body;
      if (!ReadProgram(*program, &tokens, &instructions, &first_body) || DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(tokens[0]) != D3D10_SB_PIXEL_SHADER || !EndsInOnlyReturn(instructions, first_body))
         return false;
      // Only dgVoodoo's translations of the game's pixel shaders are patched. On 2.87.x they are SM5, and its own blits, clears,
      // present and fixed function emulation are SM4. 2.81.3 (the Linux package) makes everything SM4, so there we skip the shaders
      // reading b0-b2 or TEXCOORD v1, which no translation does (the game's constants are b3/b4, its interpolators v0, v2, v3 and v5
      // up). Checked on all 262 game pixel shader blobs through both builds: the same set as 2.87.x's SM5. Of dgVoodoo's own, only
      // its zero clear (0xD51B7D97, no inputs or constants) passes, which the clamp leaves as is.
      if (DECODE_D3D10_SB_TOKENIZED_PROGRAM_MAJOR_VERSION(tokens[0]) != 5)
      {
         for (size_t i = 0; i < first_body; i++)
         {
            const Instruction& instruction = instructions[i];
            const bool own_constants = instruction.opcode == D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER && instruction.length >= 3 && tokens[instruction.begin + 2] <= 2;
            const bool input = instruction.opcode == D3D10_SB_OPCODE_DCL_INPUT_PS || instruction.opcode == D3D10_SB_OPCODE_DCL_INPUT_PS_SIV || instruction.opcode == D3D10_SB_OPCODE_DCL_INPUT_PS_SGV;
            if (own_constants || (input && instruction.length >= 3 && tokens[instruction.begin + 2] == 1))
               return false;
         }
      }
      // The color targets and their declared components. oDepth has its own operand type, and the depth test clamps it.
      std::vector<std::pair<uint32_t, uint32_t>> outputs; // Register, component mask
      for (size_t i = 0; i < first_body; i++)
      {
         const Instruction& instruction = instructions[i];
         if (instruction.opcode == D3D10_SB_OPCODE_DCL_OUTPUT && instruction.length == 3 && DECODE_D3D10_SB_OPERAND_TYPE(tokens[instruction.begin + 1]) == D3D10_SB_OPERAND_TYPE_OUTPUT)
            outputs.push_back({tokens[instruction.begin + 2], DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(tokens[instruction.begin + 1])});
      }
      if (outputs.empty())
         return false;
      const Instruction& tail = instructions[instructions.size() - 2];
      // "mov_sat o0.xyzw, rN.xyzw"
      const bool tail_in_body = instructions.size() - 1 > first_body && tail.length == 5;
      const bool tail_mov_sat = tail_in_body && tokens[tail.begin] == Opcode(D3D10_SB_OPCODE_MOV, 5, true);
      const bool tail_to_o0 = tail_mov_sat && tokens[tail.begin + 1] == Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL) && tokens[tail.begin + 2] == 0;
      const bool ps_1_x_tail = tail_to_o0 && tokens[tail.begin + 3] == Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3);
      const bool unclamp_tail = ps_1_x_tail && std::ranges::find(KEEP_CLAMP_HASHES, shader_hash) == std::end(KEEP_CLAMP_HASHES);
      uint32_t first_temp;
      std::vector<uint32_t> patched = CopyDeclarations(tokens, instructions, first_body, uint32_t(outputs.size()), &first_temp, [](size_t)
         { return std::vector<uint32_t>(); });
      const bool copied = CopyBodyWithOutputsInTemps(tokens, instructions, first_body, [&](uint32_t reg)
         {
            const auto output = std::ranges::find(outputs, reg, &std::pair<uint32_t, uint32_t>::first);
            return output == outputs.end() ? UINT32_MAX : first_temp + uint32_t(output - outputs.begin()); }, &patched);
      if (!copied)
         return false;
      if (unclamp_tail)
      {
         patched[patched.size() - tail.length] &= ~ENCODE_D3D10_SB_INSTRUCTION_SATURATE(true);
      }
      constexpr uint32_t mask_rgb = D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Y | D3D10_SB_OPERAND_4_COMPONENT_MASK_Z;
      constexpr uint32_t immediate = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
      for (size_t k = 0; k < outputs.size(); k++)
      {
         const auto [reg, mask] = outputs[k];
         const uint32_t temp = first_temp + uint32_t(k);
         const uint32_t floored = reg == 0 ? (mask & mask_rgb) : 0;
         const uint32_t saturated = mask & ~floored;
         if (floored != 0)
            patched.insert(patched.end(), {ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MAX) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(10), Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, floored), reg,
                                             Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3), temp, immediate, 0, 0, 0, 0});
         if (saturated != 0)
            patched.insert(patched.end(), {ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MOV) | ENCODE_D3D10_SB_INSTRUCTION_SATURATE(true) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(5),
                                             Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, saturated), reg, Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3), temp});
      }
      patched.insert(patched.end(), tokens.begin() + instructions.back().begin, tokens.end());
      WriteProgram(&patched, program);
      return true;
   }
} // namespace OutputClamp
