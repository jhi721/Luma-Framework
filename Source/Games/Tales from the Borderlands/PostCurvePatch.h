#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <vector>

#include "..\..\Core\includes\dxbc.h"

// Extends the tone curves of the final post pass ("TFTB::post_pixel_shaders") above their pivot, so HDR keeps what vanilla compressed
// into [0, 1]. Each curve block (dgVoodoo's translation of the SM3 "BufferPost" curve) is
//   x = min(u, clamp)                                    clamp cb4[45] / cb4[46], the block's "min"
//   s = step(x >= p)                                     p = cb4[17].x, cb4[17].y, cb4[35] or cb4[36]
//   (a, b, c, d) = base + s * delta                      the lower and the upper segment of a rational curve
//   F = (a * x + b) * R,  R = 1 / max(c * x + d, 1e-4)   R behind a guarded reciprocal ("movc r, r != 0, 1 / r, 1e37")
// The clamp picks one of four layouts:
//   cb4[45].w     rows 13 (base) and 14 (delta), pivot cb4[17].x
//   cb4[46].w     rows 15 and 16, pivot cb4[17].y
//   cb4[45].xyz   per channel rows 27-30 (a-d) and 31-34, pivot cb4[35]
//   cb4[46].xyz   per channel rows 37-40 and 41-44, pivot cb4[36]
// A shader has one to four blocks: two blended by depth (27 and 37, or 13 and 15), possibly both pairs in a row. u and F are gamma 2.2
// encoded, as the frame, and the pivot is the step threshold between the segments (live gameplay constants: cb4[13] = (0.2333, 0, -0.3,
// 0.25), cb4[14] = (0.6, -0.0917, 0.8, -0.025), cb4[17].x = 0.25).
//
// Above the pivot, where the extension is on (the float at byte "extension_offset" of cb<settings_slot>, Luma's settings, is != 0; HDR
// only, SDR stays vanilla), F becomes the curve's tangent at p. We take it in linear light: both sides are decoded with 2.2 and the
// result is encoded back. With k = F'(p) * p / F(p) (F' of the upper segment, computed analytically),
//   E(u) = F(p) * (1 + k * ((u / p)^2.2 - 1))^(1 / 2.2)
// on the unclamped input u. The replacement goes in at the block's last multiply, by setting the numerator to E and R to 1. Below the
// pivot, or with the extension off, every original instruction runs on the original values, so the output is bit exact vanilla. The
// numerator and R are found by tracking which clamp channel feeds each temp component, so the fxc and dgVoodoo interleaving doesn't
// matter. The saturating levels ("mad_sat" on cb4[18], after the curves) become a "max(0)" where the extension is on.
//
// The INTENSITY permutations then divide by cb4[12]: D = (x F + y) / (Y' + w), with the luma Y' = dot(F, (0.3, 0.59, 0.11)) (BT.601 era
// weights on the encoded F). This is Reinhard on Y' (black -> 0, white W -> 1, asymptote x), as the exe's tonemap parameter writer
// shows. Where Y' > W and the extension is on, we divide its denominator by s = E(Y') / g(Y'), with g the gray response and E its
// tangent at W in linear light (decoded with 2.2, as above). D then scales by s and the channel ratios stay. W and g'(W) come from the
// live cb4[12]. The levels permutations ("F * w + xyz") need nothing.
//
// Returns null for a shader without a curve block, levels or divide, or with a block whose shape doesn't match. Both dgVoodoo builds'
// translations match: 2.87.6 (ps_5_0) and 2.81.3 (ps_4_0, which writes "div l(1.0)" for "rcp", one component immediates and full
// swizzles on scalar destinations). An offline WARP check covers every translation of both.
inline std::unique_ptr<std::byte[]> ExtendPostCurve(const std::byte* code, size_t* size, uint32_t settings_slot, uint32_t extension_offset)
{
   if (*size % sizeof(uint32_t) != 0)
      return nullptr;
   DXBC::Chunk program{.fourcc = DXBC::FourCC("SHEX"), .data = std::vector<uint8_t>(8 + *size)};
   const uint32_t header[2] = {0, uint32_t(program.data.size() / sizeof(uint32_t))};
   std::memcpy(program.data.data(), header, sizeof(header));
   std::memcpy(program.data.data() + sizeof(header), code, *size);
   std::vector<uint32_t> tokens;
   std::vector<DXBC::Instruction> instructions;
   size_t first_body = 0;
   if (!DXBC::ReadProgram(program, &tokens, &instructions, &first_body))
      return nullptr;

   uint32_t temp_count = 0;
   size_t last_constant_buffer = first_body;
   for (size_t i = 0; i < first_body; i++)
   {
      if (instructions[i].opcode == D3D10_SB_OPCODE_DCL_TEMPS)
      {
         temp_count = tokens[instructions[i].begin + 1];
      }
      if (instructions[i].opcode != D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER)
         continue;
      // Luma's settings go after the shader's last cbuffer: their slot must be free
      if (instructions[i].length != 4 || tokens[instructions[i].begin + 2] == settings_slot)
         return nullptr;
      last_constant_buffer = i;
   }
   if (last_constant_buffer == first_body)
      return nullptr;

   // An operand's [begin, end) tokens; "index" is its first index token, "row" its second (cb rows), UINT32_MAX if not immediate
   struct Operand
   {
      size_t begin = 0;
      size_t end = 0;
      uint32_t index = UINT32_MAX;
      uint32_t row = UINT32_MAX;
   };
   const auto read_operands = [&](const DXBC::Instruction& instruction, std::vector<Operand>* operands)
   {
      const size_t end = instruction.begin + instruction.length;
      size_t i = instruction.begin + 1;
      for (uint32_t extended = tokens[instruction.begin]; DECODE_IS_D3D10_SB_OPCODE_EXTENDED(extended); extended = tokens[i++])
      {
         if (i >= end)
            return false;
      }
      while (i < end)
      {
         Operand operand{.begin = i};
         i = DXBC::WalkOperand(tokens, i, end, [](size_t, size_t)
            { return true; });
         if (i == 0)
            return false;
         operand.end = i;
         const uint32_t token = tokens[operand.begin];
         size_t index_position = operand.begin + 1;
         for (uint32_t extended = token; DECODE_IS_D3D10_SB_OPERAND_EXTENDED(extended); extended = tokens[index_position++])
         {
         }
         const uint32_t dimensions = DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(token);
         if (DECODE_D3D10_SB_OPERAND_TYPE(token) != D3D10_SB_OPERAND_TYPE_IMMEDIATE32 && dimensions >= 1 && DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, token) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
         {
            operand.index = tokens[index_position];
            if (dimensions == 2 && DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, token) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
            {
               operand.row = tokens[index_position + 1];
            }
         }
         operands->push_back(operand);
      }
      return true;
   };
   const auto type = [&](const Operand& operand)
   {
      return DECODE_D3D10_SB_OPERAND_TYPE(tokens[operand.begin]);
   };
   // The source component a destination component "k" reads
   const auto component = [&](const Operand& operand, uint32_t k) -> uint32_t
   {
      const uint32_t token = tokens[operand.begin];
      if (DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(token) != D3D10_SB_OPERAND_4_COMPONENT)
         return 0;
      switch (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(token))
      {
      case D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE:
         return DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(token, k);
      case D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE:
         return DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(token);
      default:
         return k;
      }
   };
   const auto mask = [&](const Operand& operand)
   {
      return uint32_t(DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(tokens[operand.begin])) >> 4;
   };
   const auto is_temp = [&](const Operand& operand)
   {
      return type(operand) == D3D10_SB_OPERAND_TYPE_TEMP && operand.index < temp_count;
   };
   const auto writes_temp = [&](const Operand& operand)
   {
      return is_temp(operand) &&
             DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(tokens[operand.begin]) == D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE;
   };
   const auto is_immediate = [&](const Operand& operand, float value)
   {
      const uint32_t bits = std::bit_cast<uint32_t>(value);
      return type(operand) == D3D10_SB_OPERAND_TYPE_IMMEDIATE32 && operand.end > operand.begin + 1 &&
             std::all_of(tokens.begin() + operand.begin + 1, tokens.begin() + operand.end, [bits](uint32_t token)
                { return token == bits; });
   };

   struct Block
   {
      bool scalar = false;    // One coefficient per row (cb4[13-16]), else per channel rows (cb4[27-44])
      bool first_row = false; // Clamped by cb4[45] (curve rows 13 / 27), else cb4[46] (15 / 37)
      size_t clamp = 0;
      Operand clamp_source = {}; // u, unclamped
      uint32_t clamp_mask = 0;
      uint32_t constant_swizzle = 0; // The clamp's cb4 swizzle bits, reused on the block's per channel rows
      size_t consumer = SIZE_MAX;
      std::vector<std::array<uint32_t, 3>> reads; // (temp, component, channel) of the numerator and of R at the consumer
      std::vector<std::array<uint32_t, 3>> ones;
   };
   std::vector<Block> blocks;
   std::vector<size_t> levels;
   struct Divide
   {
      size_t instruction = 0;
      uint32_t denominator = 0;
      uint32_t denominator_component = 0;
      uint32_t luma = 0;
      uint32_t luma_component = 0;
   };
   std::vector<Divide> divides;

   // Which (block, channel) of a clamp each temp component derives from: the latest block wins, channel -1 = mixed. "guard" marks the
   // components R's guarded reciprocal wrote.
   struct Tag
   {
      int32_t block = -1;
      int32_t channel = -1;
      bool guard = false;
   };
   std::vector<std::array<Tag, 4>> tags(temp_count);
   const auto merge = [](Tag* tag, const Tag& source)
   {
      if (source.block > tag->block)
      {
         *tag = {.block = source.block, .channel = source.channel};
      }
      else if (source.block == tag->block && source.channel != tag->channel)
      {
         tag->channel = -1;
      }
   };
   const auto read_tag = [&](const Operand& operand, uint32_t k)
   {
      return is_temp(operand) ? tags[operand.index][component(operand, k)] : Tag{};
   };
   constexpr float rcp_guard = 1e37f;

   std::vector<Operand> operands;
   for (size_t i = first_body; i < instructions.size(); i++)
   {
      const DXBC::Instruction& instruction = instructions[i];
      operands.clear();
      if (!read_operands(instruction, &operands))
         return nullptr;
      const bool saturate = DECODE_IS_D3D10_SB_INSTRUCTION_SATURATE_ENABLED(tokens[instruction.begin]);
      const auto is_constant = [&](const Operand& operand, uint32_t row)
      {
         return type(operand) == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER && operand.index == 4 && operand.row == row;
      };

      if (instruction.opcode == D3D10_SB_OPCODE_MAD && saturate && operands.size() == 4 && (is_constant(operands[2], 18) || is_constant(operands[3], 18)))
      {
         levels.push_back(i);
      }

      // The divide's denominator: "add denominator.k, Y', cb4[12].w" (either order), a single component of plain temps
      if (instruction.opcode == D3D10_SB_OPCODE_ADD && !saturate && operands.size() == 3 && writes_temp(operands[0]) && std::has_single_bit(mask(operands[0])))
      {
         const uint32_t k = uint32_t(std::countr_zero(mask(operands[0])));
         for (size_t source = 1; source <= 2; source++)
         {
            const Operand& constant = operands[source];
            const Operand& value = operands[3 - source];
            if (is_constant(constant, 12) && component(constant, k) == 3 && is_temp(value) &&
                !DECODE_IS_D3D10_SB_OPERAND_EXTENDED(tokens[value.begin]) && !DECODE_IS_D3D10_SB_OPERAND_EXTENDED(tokens[constant.begin]))
            {
               divides.push_back({.instruction = i, .denominator = operands[0].index, .denominator_component = k, .luma = value.index, .luma_component = component(value, k)});
               break;
            }
         }
      }

      // The consumer: the multiply of the numerator by R, both of the same block and channel on every component
      if ((instruction.opcode == D3D10_SB_OPCODE_MUL || instruction.opcode == D3D10_SB_OPCODE_MAD) && !saturate && operands.size() >= 3)
      {
         const Operand& first = operands[1];
         const Operand& second = operands[2];
         std::vector<std::array<uint32_t, 3>> reads;
         std::vector<std::array<uint32_t, 3>> ones;
         int32_t block = -1;
         bool consumer = type(operands[0]) != D3D10_SB_OPERAND_TYPE_IMMEDIATE32 && is_temp(first) && is_temp(second) && first.index != second.index;
         for (uint32_t k = 0; consumer && k < 4; k++)
         {
            if ((mask(operands[0]) & (1u << k)) == 0)
               continue;
            const Tag a = read_tag(first, k);
            const Tag b = read_tag(second, k);
            consumer = a.guard != b.guard && a.block >= 0 && a.channel >= 0 && a.block == b.block && a.channel == b.channel && (block < 0 || block == a.block);
            block = a.block;
            const Operand& numerator = a.guard ? second : first;
            const Operand& reciprocal = a.guard ? first : second;
            reads.push_back({numerator.index, component(numerator, k), uint32_t(a.channel)});
            ones.push_back({reciprocal.index, component(reciprocal, k), uint32_t(a.channel)});
         }
         if (consumer && block >= 0)
         {
            // A second product of the same registers (some permutations lerp F to another texture with "mad n, -R, t") is covered by
            // the first one's replacement. Anything else isn't the known shape.
            const auto covered = [](const auto& later, const auto& first)
            {
               return std::ranges::all_of(later, [&](const auto& read)
                  { return std::ranges::find(first, read) != first.end(); });
            };
            Block& consumed = blocks[block];
            if (consumed.consumer == SIZE_MAX)
            {
               consumed.consumer = i;
               consumed.reads = std::move(reads);
               consumed.ones = std::move(ones);
            }
            else if (!covered(reads, consumed.reads) || !covered(ones, consumed.ones))
            {
               return nullptr;
            }
         }
      }

      // The clamp: "min" of a temp and cb4[45] / cb4[46]
      std::optional<Block> clamp;
      if (instruction.opcode == D3D10_SB_OPCODE_MIN && !saturate && operands.size() == 3 && writes_temp(operands[0]))
      {
         for (size_t source = 1; source <= 2; source++)
         {
            const Operand& constant = operands[source];
            const Operand& value = operands[3 - source];
            if (!(is_constant(constant, 45) || is_constant(constant, 46)) || type(value) != D3D10_SB_OPERAND_TYPE_TEMP)
               continue;
            const uint32_t clamp_mask = mask(operands[0]);
            bool scalar = true;
            bool vector = true;
            for (uint32_t k = 0; k < 4; k++)
            {
               if ((clamp_mask & (1u << k)) != 0)
               {
                  scalar &= component(constant, k) == 3;
                  vector &= component(constant, k) != 3;
               }
            }
            if (!scalar && !vector)
               return nullptr;
            clamp = Block{.scalar = scalar, .first_row = constant.row == 45, .clamp = i, .clamp_source = value, .clamp_mask = clamp_mask, .constant_swizzle = tokens[constant.begin] & D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MASK};
         }
      }

      // Propagate the tags to the destination (operand 0): per component for component wise opcodes, else every component read
      if (operands.empty() || !is_temp(operands[0]))
         continue;
      std::array<Tag, 4> written = tags[operands[0].index];
      const bool component_wise = instruction.opcode != D3D10_SB_OPCODE_DP2 && instruction.opcode != D3D10_SB_OPCODE_DP3 && instruction.opcode != D3D10_SB_OPCODE_DP4 &&
                                  instruction.opcode != D3D10_SB_OPCODE_SAMPLE && instruction.opcode != D3D10_SB_OPCODE_SAMPLE_L && instruction.opcode != D3D10_SB_OPCODE_SAMPLE_B &&
                                  instruction.opcode != D3D10_SB_OPCODE_SAMPLE_D;
      for (uint32_t k = 0; k < 4; k++)
      {
         if ((mask(operands[0]) & (1u << k)) == 0)
            continue;
         Tag tag;
         for (size_t source = 1; source < operands.size(); source++)
         {
            if (component_wise)
            {
               merge(&tag, read_tag(operands[source], k));
               continue;
            }
            for (uint32_t j = 0; j < 4; j++)
            {
               merge(&tag, read_tag(operands[source], j));
            }
         }
         if (!component_wise && tag.block >= 0)
         {
            tag.channel = -1;
         }
         if (clamp)
         {
            tag = {.block = int32_t(blocks.size()), .channel = int32_t(k)};
         }
         tag.guard = instruction.opcode == D3D10_SB_OPCODE_MOVC && operands.size() == 4 && is_immediate(operands[3], rcp_guard);
         written[k] = tag;
      }
      tags[operands[0].index] = written;
      if (clamp)
      {
         blocks.push_back(*clamp);
      }
   }
   if (blocks.empty() && levels.empty() && divides.empty())
      return nullptr;
   if (std::ranges::any_of(blocks, [](const Block& block)
          { return block.consumer == SIZE_MAX; }))
      return nullptr;

   const uint32_t extension_row = extension_offset / 16;
   const uint32_t extension_component = (extension_offset % 16) / 4;
   constexpr uint32_t constant_buffer_operand = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER) |
                                                ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_2D) | ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32) |
                                                ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, D3D10_SB_OPERAND_INDEX_IMMEDIATE32) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE);
   // One u per block (live from its clamp to its consumer), then scratch
   constexpr uint32_t scratch_count = 6;
   uint32_t first_added = 0;
   std::vector<uint32_t> patched = DXBC::CopyDeclarations(tokens, instructions, first_body, uint32_t(blocks.size()) + scratch_count, &first_added, [&](size_t i)
      {
         if (i != last_constant_buffer)
            return std::vector<uint32_t>();
         return std::vector<uint32_t>{DXBC::Opcode(D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER, 4) | ENCODE_D3D10_SB_D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN(D3D10_SB_CONSTANT_BUFFER_IMMEDIATE_INDEXED),
            constant_buffer_operand | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(0, 1, 2, 3), settings_slot, extension_row + 1}; });
   const uint32_t first_scratch = first_added + uint32_t(blocks.size());

   using Tokens = std::vector<uint32_t>;
   const auto emit = [&](D3D10_SB_OPCODE_TYPE opcode, std::initializer_list<Tokens> instruction_operands, bool saturate = false)
   {
      size_t length = 1;
      for (const Tokens& operand : instruction_operands)
      {
         length += operand.size();
      }
      patched.push_back(DXBC::Opcode(opcode, uint32_t(length), saturate));
      for (const Tokens& operand : instruction_operands)
      {
         patched.append_range(operand);
      }
   };
   const auto copy = [&](const Operand& operand)
   {
      return Tokens(tokens.begin() + operand.begin, tokens.begin() + operand.end);
   };
   const auto destination = [](uint32_t temp, uint32_t component_mask)
   {
      return Tokens{DXBC::Destination(D3D10_SB_OPERAND_TYPE_TEMP, component_mask << 4), temp};
   };
   const auto source = [](uint32_t temp, uint32_t x, uint32_t y, uint32_t z, uint32_t w)
   {
      return Tokens{DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, x, y, z, w), temp};
   };
   const auto xyzw = [&](uint32_t temp)
   {
      return source(temp, 0, 1, 2, 3);
   };
   const auto negated = [](Tokens operand)
   {
      operand[0] |= ENCODE_D3D10_SB_OPERAND_EXTENDED(true);
      operand.insert(operand.begin() + 1, ENCODE_D3D10_SB_EXTENDED_OPERAND_MODIFIER(D3D10_SB_OPERAND_MODIFIER_NEG));
      return operand;
   };
   const auto splat = [](float value)
   {
      const uint32_t bits = std::bit_cast<uint32_t>(value);
      return Tokens{ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32), bits, bits, bits, bits};
   };
   const auto constant = [&](uint32_t row, uint32_t swizzle)
   {
      return Tokens{constant_buffer_operand | swizzle, 4, row};
   };
   // The extension flag != 0, in every component of "temp"
   const auto extension_flag = [&](uint32_t temp)
   {
      emit(D3D10_SB_OPCODE_NE, {destination(temp, 0xF),
                                  Tokens{constant_buffer_operand | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(extension_component, extension_component, extension_component, extension_component), settings_slot, extension_row},
                                  splat(0.f)});
   };

   const uint32_t a = first_scratch;
   const uint32_t b = first_scratch + 1;
   const uint32_t c = first_scratch + 2;
   const uint32_t d = first_scratch + 3;
   const uint32_t pivot = first_scratch + 4;
   const uint32_t extended = first_scratch + 5;
   // (1 + k * ((value / p)^2.2 - 1))^(1 / 2.2) into "temp", k in "a"
   const auto gamma_tangent = [&](uint32_t temp, uint32_t component_mask, const Tokens& value)
   {
      emit(D3D10_SB_OPCODE_DIV, {destination(temp, component_mask), value, xyzw(pivot)});
      emit(D3D10_SB_OPCODE_LOG, {destination(temp, component_mask), xyzw(temp)});
      emit(D3D10_SB_OPCODE_MUL, {destination(temp, component_mask), xyzw(temp), splat(2.2f)});
      emit(D3D10_SB_OPCODE_EXP, {destination(temp, component_mask), xyzw(temp)});
      emit(D3D10_SB_OPCODE_ADD, {destination(temp, component_mask), xyzw(temp), splat(-1.f)});
      emit(D3D10_SB_OPCODE_MAD, {destination(temp, component_mask), xyzw(temp), xyzw(a), splat(1.f)});
      emit(D3D10_SB_OPCODE_MAX, {destination(temp, component_mask), xyzw(temp), splat(0.f)});
      emit(D3D10_SB_OPCODE_LOG, {destination(temp, component_mask), xyzw(temp)});
      emit(D3D10_SB_OPCODE_MUL, {destination(temp, component_mask), xyzw(temp), splat(1.f / 2.2f)});
      emit(D3D10_SB_OPCODE_EXP, {destination(temp, component_mask), xyzw(temp)});
   };
   for (size_t i = first_body; i < instructions.size(); i++)
   {
      const DXBC::Instruction& instruction = instructions[i];
      const auto block = std::ranges::find_if(blocks, [i](const Block& block)
         { return block.clamp == i; });
      if (block != blocks.end())
      {
         emit(D3D10_SB_OPCODE_MOV, {destination(first_added + uint32_t(block - blocks.begin()), block->clamp_mask), copy(block->clamp_source)});
      }

      const auto consumed = std::ranges::find_if(blocks, [i](const Block& block)
         { return block.consumer == i; });
      if (consumed != blocks.end())
      {
         const uint32_t u = first_added + uint32_t(consumed - blocks.begin());
         const uint32_t m = consumed->clamp_mask;
         // Coefficient "q" (a-d) of the lower segment and its upper segment's delta (the next row, or 4 rows on)
         const auto coefficient = [&](uint32_t q)
         {
            if (consumed->scalar)
            {
               const uint32_t row = consumed->first_row ? 13 : 15;
               const uint32_t qqqq = ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(q, q, q, q);
               return std::array<Tokens, 2>{constant(row, qqqq), constant(row + 1, qqqq)};
            }
            const uint32_t row = (consumed->first_row ? 27 : 37) + q;
            return std::array<Tokens, 2>{constant(row, consumed->constant_swizzle), constant(row + 4, consumed->constant_swizzle)};
         };
         // p: cb4[17].x / .y, or the per channel rows cb4[35] / cb4[36]
         const uint32_t p = consumed->first_row ? 0 : 1;
         const Tokens pivot_row = consumed->scalar ? constant(17, ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(p, p, p, p)) : constant(35 + p, consumed->constant_swizzle);
         // The upper segment's coefficients and p
         for (const uint32_t q : {0u, 1u, 2u, 3u})
         {
            const auto [base, delta] = coefficient(q);
            emit(D3D10_SB_OPCODE_ADD, {destination(a + q, m), base, delta});
         }
         emit(D3D10_SB_OPCODE_MOV, {destination(pivot, m), pivot_row});
         // n = a p + b, e = c p + d; k = F'(p) p / F(p) = (a e - c n) p / (n e); F(p) = n / max(e, 1e-4)
         emit(D3D10_SB_OPCODE_MAD, {destination(b, m), xyzw(a), xyzw(pivot), xyzw(b)});
         emit(D3D10_SB_OPCODE_MAD, {destination(d, m), xyzw(c), xyzw(pivot), xyzw(d)});
         emit(D3D10_SB_OPCODE_MUL, {destination(a, m), xyzw(a), xyzw(d)});
         emit(D3D10_SB_OPCODE_MUL, {destination(c, m), xyzw(c), xyzw(b)});
         emit(D3D10_SB_OPCODE_ADD, {destination(a, m), xyzw(a), negated(xyzw(c))});
         emit(D3D10_SB_OPCODE_MUL, {destination(a, m), xyzw(a), xyzw(pivot)});
         emit(D3D10_SB_OPCODE_MUL, {destination(c, m), xyzw(b), xyzw(d)});
         emit(D3D10_SB_OPCODE_DIV, {destination(a, m), xyzw(a), xyzw(c)});
         emit(D3D10_SB_OPCODE_MAX, {destination(d, m), xyzw(d), splat(1e-4f)});
         emit(D3D10_SB_OPCODE_DIV, {destination(b, m), xyzw(b), xyzw(d)});
         // E = F(p) * (1 + k * ((u / p)^2.2 - 1))^(1 / 2.2)
         gamma_tangent(c, m, xyzw(u));
         emit(D3D10_SB_OPCODE_MUL, {destination(c, m), xyzw(c), xyzw(b)});
         // Extended where u > p, p > 0 and F(p) > 0, with the extension on
         emit(D3D10_SB_OPCODE_LT, {destination(extended, m), xyzw(pivot), xyzw(u)});
         emit(D3D10_SB_OPCODE_MIN, {destination(a, m), xyzw(pivot), xyzw(b)});
         emit(D3D10_SB_OPCODE_LT, {destination(a, m), splat(0.f), xyzw(a)});
         emit(D3D10_SB_OPCODE_AND, {destination(extended, m), xyzw(extended), xyzw(a)});
         extension_flag(a);
         emit(D3D10_SB_OPCODE_AND, {destination(extended, m), xyzw(extended), xyzw(a)});
         // Numerator = E, R = 1: the consumer's product (and anything it adds) then carries E
         for (const auto& [temp, k, channel] : consumed->reads)
         {
            emit(D3D10_SB_OPCODE_MOVC, {destination(temp, 1u << k), source(extended, channel, channel, channel, channel), source(c, channel, channel, channel, channel), source(temp, k, k, k, k)});
         }
         for (const auto& [temp, k, channel] : consumed->ones)
         {
            emit(D3D10_SB_OPCODE_MOVC, {destination(temp, 1u << k), source(extended, channel, channel, channel, channel), splat(1.f), source(temp, k, k, k, k)});
         }
      }

      if (const auto divide = std::ranges::find(divides, i, &Divide::instruction); divide != divides.end())
      {
         // x, y, w of cb4[12]; W = (w - y) / (x - 1) is where the gray response g(Y') = (x Y' + y) / (Y' + w) reaches 1, so the tangent
         // needs only k = g'(W) W, g'(W) = (x w - y) / (W + w)^2. Computed before the "add", which may overwrite Y'.
         const Tokens x = constant(12, ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(0, 0, 0, 0));
         const Tokens y = constant(12, ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(1, 1, 1, 1));
         const Tokens w = constant(12, ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(3, 3, 3, 3));
         const uint32_t l = divide->luma_component;
         const Tokens luma = source(divide->luma, l, l, l, l);
         emit(D3D10_SB_OPCODE_ADD, {destination(a, 1), x, splat(-1.f)});
         emit(D3D10_SB_OPCODE_ADD, {destination(pivot, 1), w, negated(y)});
         emit(D3D10_SB_OPCODE_DIV, {destination(pivot, 1), xyzw(pivot), xyzw(a)});
         emit(D3D10_SB_OPCODE_MAD, {destination(c, 1), x, w, negated(y)});
         emit(D3D10_SB_OPCODE_ADD, {destination(d, 1), xyzw(pivot), w});
         emit(D3D10_SB_OPCODE_MUL, {destination(d, 1), xyzw(d), xyzw(d)});
         emit(D3D10_SB_OPCODE_DIV, {destination(c, 1), xyzw(c), xyzw(d)});
         emit(D3D10_SB_OPCODE_MUL, {destination(a, 1), xyzw(c), xyzw(pivot)});
         // g(Y'), then E(Y') = (1 + k * ((Y' / W)^2.2 - 1))^(1 / 2.2) and the scale s = E(Y') / g(Y')
         emit(D3D10_SB_OPCODE_MAD, {destination(c, 1), x, luma, y});
         emit(D3D10_SB_OPCODE_ADD, {destination(d, 1), luma, w});
         emit(D3D10_SB_OPCODE_DIV, {destination(c, 1), xyzw(c), xyzw(d)});
         gamma_tangent(d, 1, luma);
         emit(D3D10_SB_OPCODE_DIV, {destination(d, 1), xyzw(d), xyzw(c)});
         // Extended where Y' > W > 0, g(Y') > 0 and s >= 1 (NaNs compare false), with the extension on
         emit(D3D10_SB_OPCODE_LT, {destination(extended, 1), xyzw(pivot), luma});
         emit(D3D10_SB_OPCODE_LT, {destination(b, 1), splat(0.f), xyzw(pivot)});
         emit(D3D10_SB_OPCODE_AND, {destination(extended, 1), xyzw(extended), xyzw(b)});
         emit(D3D10_SB_OPCODE_LT, {destination(b, 1), splat(0.f), xyzw(c)});
         emit(D3D10_SB_OPCODE_AND, {destination(extended, 1), xyzw(extended), xyzw(b)});
         emit(D3D10_SB_OPCODE_GE, {destination(b, 1), xyzw(d), splat(1.f)});
         emit(D3D10_SB_OPCODE_AND, {destination(extended, 1), xyzw(extended), xyzw(b)});
         extension_flag(b);
         emit(D3D10_SB_OPCODE_AND, {destination(extended, 1), xyzw(extended), xyzw(b)});
         patched.insert(patched.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
         // Denominator / s: the shader's guarded reciprocal then multiplies the numerator by s / denominator
         const uint32_t k = divide->denominator_component;
         const Tokens denominator = source(divide->denominator, k, k, k, k);
         emit(D3D10_SB_OPCODE_DIV, {destination(b, 1), denominator, xyzw(d)});
         emit(D3D10_SB_OPCODE_MOVC, {destination(divide->denominator, 1u << k), source(extended, 0, 0, 0, 0), source(b, 0, 0, 0, 0), denominator});
         continue;
      }

      if (std::ranges::find(levels, i) != levels.end())
      {
         // mad_sat -> max(mad, 0) where the extension is on
         operands.clear();
         read_operands(instruction, &operands);
         emit(D3D10_SB_OPCODE_MAD, {destination(a, 0xF), copy(operands[1]), copy(operands[2]), copy(operands[3])}, true);
         emit(D3D10_SB_OPCODE_MAD, {destination(b, 0xF), copy(operands[1]), copy(operands[2]), copy(operands[3])});
         emit(D3D10_SB_OPCODE_MAX, {destination(b, 0xF), xyzw(b), splat(0.f)});
         extension_flag(c);
         emit(D3D10_SB_OPCODE_MOVC, {copy(operands[0]), xyzw(c), xyzw(b), xyzw(a)});
         continue;
      }
      patched.insert(patched.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
   }

   *size = (patched.size() - 2) * sizeof(uint32_t);
   auto new_code = std::make_unique<std::byte[]>(*size);
   std::memcpy(new_code.get(), patched.data() + 2, *size);
   return new_code;
}
