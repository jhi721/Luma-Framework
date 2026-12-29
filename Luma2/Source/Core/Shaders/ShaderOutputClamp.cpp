#include "Shaders/ShaderOutputClamp.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

#include "Effects/MotionVectors/MotionVectorDxbc.hpp"
#include "Shaders/ShaderOutputClampSpirv.hpp"
#include "Shaders/ShaderSpirv.hpp"

namespace Luma {
namespace Shaders {
namespace Patching {
std::optional<std::vector<uint8_t>> ClampOutput0(std::span<const uint8_t> code, OutputClamp clamp, uint32_t components, uint32_t locations)
{
   namespace Dxbc = Effects::MotionVectors::Dxbc;
   if (code.size() % sizeof(uint32_t) != 0)
      return std::nullopt;
   if (const std::span<const uint32_t> words = Spirv::GetWords(code); !words.empty())
   {
      const std::optional<std::vector<uint32_t>> clamped = ClampSpirvOutput0(words, clamp, components, locations);
      if (!clamped)
         return std::nullopt;
      const auto* bytes = reinterpret_cast<const uint8_t*>(clamped->data());
      return std::vector<uint8_t>(bytes, bytes + clamped->size() * sizeof(uint32_t));
   }
   if (locations != 1)
      return std::nullopt;
   // The version isn't read
   constexpr size_t HEADER_TOKENS = 2;
   Dxbc::Chunk program = {.fourcc = Dxbc::FourCC("SHEX"), .data = std::vector<uint8_t>(HEADER_TOKENS * sizeof(uint32_t) + code.size())};
   const uint32_t header[HEADER_TOKENS] = {0, uint32_t(program.data.size() / sizeof(uint32_t))};
   std::memcpy(program.data.data(), header, sizeof(header));
   std::ranges::copy(code, program.data.begin() + sizeof(header));
   std::vector<uint32_t> tokens;
   std::vector<Dxbc::Instruction> instructions;
   size_t first_body = 0;
   if (!Dxbc::ReadProgram(program, &tokens, &instructions, &first_body) || first_body >= instructions.size() || instructions.back().opcode != D3D10_SB_OPCODE_RET)
      return std::nullopt;
   const auto returns = [](const Dxbc::Instruction& instruction) { return instruction.opcode == D3D10_SB_OPCODE_RET || instruction.opcode == D3D10_SB_OPCODE_RETC; };
   if (std::any_of(instructions.begin() + first_body, instructions.end() - 1, returns))
      return std::nullopt;
   // BlendInput: rgb gets the max, alpha the saturate
   const uint32_t mask = components & (clamp == OutputClamp::BlendInput ? 0x7 : 0xF);
   const bool alpha = clamp == OutputClamp::BlendInput && (components & 0x8) != 0;
   if (mask == 0 && !alpha)
      return std::nullopt;

   // o0's writes go to an added temp, copied to o0 clamped before the ret: reading an output ("mov_sat o0, o0") isn't something fxc
   // emits, and WARP's shader JIT crashes on it
   uint32_t color = 0;
   std::vector<uint32_t> patched = Dxbc::CopyDeclarations(tokens, instructions, first_body, 1, &color, [](size_t) { return std::vector<uint32_t>(); });
   for (size_t i = first_body; i + 1 < instructions.size(); i++)
   {
      const Dxbc::Instruction& instruction = instructions[i];
      const size_t offset = patched.size();
      patched.insert(patched.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
      if (instruction.opcode == D3D10_SB_OPCODE_CUSTOMDATA)
         continue;
      const bool supported = Dxbc::WalkOperands(tokens, instruction, [&](size_t token_position, size_t index_position) {
         uint32_t& token = patched[offset + token_position - instruction.begin];
         if (DECODE_D3D10_SB_OPERAND_TYPE(token) != D3D10_SB_OPERAND_TYPE_OUTPUT)
            return true;
         if (index_position == Dxbc::NO_INDEX || DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, token) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
            return false;
         if (tokens[index_position] == 0)
         {
            token = (token & ~D3D10_SB_OPERAND_TYPE_MASK) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_TEMP);
            patched[offset + index_position - instruction.begin] = color;
         }
         return true;
      });
      if (!supported)
         return std::nullopt;
   }

   // Signature masks are plain component bits (x = 1), the operand token masks the same shifted
   const auto output = [](uint32_t written) { return Dxbc::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, written << 4); };
   constexpr uint32_t COLOR = Dxbc::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3);
   constexpr uint32_t IMMEDIATE = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
   const auto append = [&](std::initializer_list<uint32_t> added) { patched.insert(patched.end(), added); };
   constexpr uint32_t ALL = Dxbc::Destination(D3D10_SB_OPERAND_TYPE_TEMP, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL);
   switch (clamp)
   {
   case OutputClamp::Saturate:
      append({Dxbc::Opcode(D3D10_SB_OPCODE_MOV, 5, true), output(mask), 0, COLOR, color});
      break;
   case OutputClamp::Unorm8:
   {
      // mov_sat | mad 255, 0.5 | round_ni | mul 1 / 255: UNORM's round to nearest
      constexpr uint32_t SCALE = std::bit_cast<uint32_t>(255.f);
      constexpr uint32_t HALF = std::bit_cast<uint32_t>(0.5f);
      constexpr uint32_t INVERSE_SCALE = std::bit_cast<uint32_t>(1.f / 255.f);
      append({Dxbc::Opcode(D3D10_SB_OPCODE_MOV, 5, true), ALL, color, COLOR, color});
      append({Dxbc::Opcode(D3D10_SB_OPCODE_MAD, 15), ALL, color, COLOR, color, IMMEDIATE, SCALE, SCALE, SCALE, SCALE, IMMEDIATE, HALF, HALF, HALF, HALF});
      append({Dxbc::Opcode(D3D10_SB_OPCODE_ROUND_NI, 5), ALL, color, COLOR, color});
      append({Dxbc::Opcode(D3D10_SB_OPCODE_MUL, 10), output(mask), 0, COLOR, color, IMMEDIATE, INVERSE_SCALE, INVERSE_SCALE, INVERSE_SCALE, INVERSE_SCALE});
      break;
   }
   case OutputClamp::Floor:
   {
      constexpr uint32_t LARGEST = std::bit_cast<uint32_t>(LARGEST_FLOAT11);
      append({Dxbc::Opcode(D3D10_SB_OPCODE_MAX, 10), ALL, color, COLOR, color, IMMEDIATE, 0, 0, 0, 0});
      append({Dxbc::Opcode(D3D10_SB_OPCODE_MIN, 10), output(mask), 0, COLOR, color, IMMEDIATE, LARGEST, LARGEST, LARGEST, LARGEST});
      break;
   }
   case OutputClamp::BlendInput:
      if (mask != 0)
         append({Dxbc::Opcode(D3D10_SB_OPCODE_MAX, 10), output(mask), 0, COLOR, color, IMMEDIATE, 0, 0, 0, 0});
      if (alpha)
         append({Dxbc::Opcode(D3D10_SB_OPCODE_MOV, 5, true), output(0x8), 0, COLOR, color});
      break;
   }
   patched.insert(patched.end(), tokens.begin() + instructions.back().begin, tokens.end());

   const auto bytes = std::as_bytes(std::span(patched).subspan(HEADER_TOKENS));
   std::vector<uint8_t> result(bytes.size());
   std::memcpy(result.data(), bytes.data(), bytes.size());
   return result;
}
} // namespace Patching
} // namespace Shaders
} // namespace Luma
