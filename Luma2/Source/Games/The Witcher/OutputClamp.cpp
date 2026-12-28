#include "OutputClamp.hpp"

#include "Effects/MotionVectors/MotionVectorDxbc.hpp"
#include "Shaders/ShaderOutputClamp.hpp"

#include <algorithm>
#include <cstring>

namespace OutputClamp {
namespace {
namespace Dxbc = Luma::Effects::MotionVectors::Dxbc;

// The ps_1_x translations whose vanilla look depends on the clip at 1, as 2.87.x and 2.81.3 hash pairs. Found by an offline scan: every
// ps_1_x whose color is scaled by 2 or 4 or thresholded before the tail, or blended over the destination.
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

struct Output
{
   uint32_t reg;
   uint32_t mask; // Its declared components
};

// Only dgVoodoo's translations of the game's pixel shaders are patched. On 2.87.x they are SM5, and its own blits, clears, present and
// fixed function emulation are SM4. 2.81.3 (the Linux package) makes everything SM4, so there the shaders reading b0-b2 or TEXCOORD v1 are
// skipped, which no translation does (the game's constants are b3/b4, its interpolators v0, v2, v3 and v5 up). Checked on all 262 game
// pixel shader blobs through both builds: the same set as 2.87.x's SM5. Of dgVoodoo's own, only its zero clear (0xD51B7D97, no inputs or
// constants) passes, which the clamp leaves as is.
bool IsGameTranslation(uint32_t version, const std::vector<uint32_t>& tokens, std::span<const Dxbc::Instruction> declarations)
{
   if (DECODE_D3D10_SB_TOKENIZED_PROGRAM_MAJOR_VERSION(version) == 5)
      return true;
   return std::ranges::none_of(declarations, [&](const Dxbc::Instruction& instruction) {
      if (instruction.length < 3)
         return false;
      const uint32_t reg = tokens[instruction.begin + 2];
      switch (instruction.opcode)
      {
      case D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER: return reg <= 2;
      case D3D10_SB_OPCODE_DCL_INPUT_PS:
      case D3D10_SB_OPCODE_DCL_INPUT_PS_SIV:
      case D3D10_SB_OPCODE_DCL_INPUT_PS_SGV: return reg == 1;
      default: return false;
      }
   });
}

// "mov_sat o0.xyzw, rN.xyzw"
bool IsPs1Tail(const std::vector<uint32_t>& tokens, const Dxbc::Instruction& instruction)
{
   return instruction.length == 5 && tokens[instruction.begin] == Dxbc::Opcode(D3D10_SB_OPCODE_MOV, 5, true) &&
      tokens[instruction.begin + 1] == Dxbc::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL) && tokens[instruction.begin + 2] == 0 &&
      tokens[instruction.begin + 3] == Dxbc::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3);
}
} // namespace

std::optional<std::vector<uint8_t>> Patch(std::span<const uint8_t> code, std::span<const uint8_t> container, uint32_t hash)
{
   constexpr size_t HEADER_TOKENS = 2;
   std::vector<Dxbc::Chunk> chunks;
   if (!Dxbc::ReadChunks(container.data(), container.size(), &chunks))
      return std::nullopt;
   Dxbc::Chunk* const program = Dxbc::FindChunk(&chunks, Dxbc::FourCC("SHEX"), Dxbc::FourCC("SHDR"));
   if (!program || program->data.size() < HEADER_TOKENS * sizeof(uint32_t) || code.size() % sizeof(uint32_t) != 0)
      return std::nullopt;
   // `code` over the container's own: another patch may have changed it
   program->data.resize(HEADER_TOKENS * sizeof(uint32_t));
   const uint32_t length = uint32_t(HEADER_TOKENS + code.size() / sizeof(uint32_t));
   std::memcpy(program->data.data() + sizeof(uint32_t), &length, sizeof(length));
   program->data.insert(program->data.end(), code.begin(), code.end());
   std::vector<uint32_t> tokens;
   std::vector<Dxbc::Instruction> instructions;
   size_t first_body = 0;
   if (!Dxbc::ReadProgram(*program, &tokens, &instructions, &first_body) || DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(tokens[0]) != D3D10_SB_PIXEL_SHADER)
      return std::nullopt;
   // The only return is the last instruction
   const auto returns = [](const Dxbc::Instruction& instruction) { return instruction.opcode == D3D10_SB_OPCODE_RET || instruction.opcode == D3D10_SB_OPCODE_RETC; };
   if (first_body >= instructions.size() || instructions.back().opcode != D3D10_SB_OPCODE_RET || std::any_of(instructions.begin() + first_body, instructions.end() - 1, returns))
      return std::nullopt;
   const auto declarations = std::span(instructions).first(first_body);
   if (!IsGameTranslation(tokens[0], tokens, declarations))
      return std::nullopt;
   // The color targets. oDepth has its own operand type, and the depth test clamps it.
   std::vector<Output> outputs;
   for (const Dxbc::Instruction& instruction : declarations)
   {
      if (instruction.opcode == D3D10_SB_OPCODE_DCL_OUTPUT && instruction.length == 3 && DECODE_D3D10_SB_OPERAND_TYPE(tokens[instruction.begin + 1]) == D3D10_SB_OPERAND_TYPE_OUTPUT)
         outputs.push_back({.reg = tokens[instruction.begin + 2], .mask = DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(tokens[instruction.begin + 1])});
   }
   if (outputs.empty())
      return std::nullopt;

   uint32_t first_temp = 0;
   std::vector<uint32_t> patched = Dxbc::CopyDeclarations(tokens, instructions, first_body, uint32_t(outputs.size()), &first_temp, [](size_t) { return std::vector<uint32_t>(); });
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
         if (const auto output = std::ranges::find(outputs, tokens[index_position], &Output::reg); output != outputs.end())
         {
            token = (token & ~D3D10_SB_OPERAND_TYPE_MASK) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_TEMP);
            patched[offset + index_position - instruction.begin] = first_temp + uint32_t(output - outputs.begin());
         }
         return true;
      });
      if (!supported)
         return std::nullopt;
      if (i + 2 == instructions.size() && IsPs1Tail(tokens, instruction) && !std::ranges::contains(KEEP_CLAMP_HASHES, hash))
         patched[offset] &= ~ENCODE_D3D10_SB_INSTRUCTION_SATURATE(true);
   }

   constexpr uint32_t MASK_RGB = D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Y | D3D10_SB_OPERAND_4_COMPONENT_MASK_Z;
   constexpr uint32_t VALUE = Dxbc::Source(D3D10_SB_OPERAND_TYPE_TEMP, 0, 1, 2, 3);
   constexpr uint32_t IMMEDIATE = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
   for (uint32_t temp = first_temp; const Output& output : outputs)
   {
      const uint32_t floored = output.reg == 0 ? output.mask & MASK_RGB : 0;
      if (floored != 0)
         patched.insert(patched.end(), {Dxbc::Opcode(D3D10_SB_OPCODE_MAX, 10), Dxbc::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, floored), output.reg, VALUE, temp, IMMEDIATE, 0, 0, 0, 0});
      if (const uint32_t saturated = output.mask & ~floored; saturated != 0)
         patched.insert(patched.end(), {Dxbc::Opcode(D3D10_SB_OPCODE_MOV, 5, true), Dxbc::Destination(D3D10_SB_OPERAND_TYPE_OUTPUT, saturated), output.reg, VALUE, temp});
      temp++;
   }
   patched.insert(patched.end(), tokens.begin() + instructions.back().begin, tokens.end());

   const auto bytes = std::as_bytes(std::span(patched).subspan(HEADER_TOKENS));
   std::vector<uint8_t> result(bytes.size());
   std::memcpy(result.data(), bytes.data(), bytes.size());
   return result;
}

std::vector<uint8_t> PatchSaturate(std::span<const uint8_t> container, std::string* error)
{
   constexpr size_t HEADER_SIZE = 2 * sizeof(uint32_t); // The version and the length in tokens
   *error = "no o0 to clamp";
   std::vector<Dxbc::Chunk> chunks;
   if (!Dxbc::ReadChunks(container.data(), container.size(), &chunks))
      return {};
   Dxbc::Chunk* const program = Dxbc::FindChunk(&chunks, Dxbc::FourCC("SHEX"), Dxbc::FourCC("SHDR"));
   const Dxbc::Chunk* const signature = Dxbc::FindChunk(&chunks, Dxbc::FourCC("OSGN"));
   std::vector<Dxbc::SignatureElement> outputs;
   if (!program || program->data.size() < HEADER_SIZE || !signature || !Dxbc::ReadSignature(signature->data, &outputs))
      return {};
   std::vector<uint32_t> tokens;
   std::vector<Dxbc::Instruction> instructions;
   size_t first_body = 0;
   if (!Dxbc::ReadProgram(*program, &tokens, &instructions, &first_body) || !IsGameTranslation(tokens[0], tokens, std::span(instructions).first(first_body)))
   {
      *error = "not the game's";
      return {};
   }
   const auto color = std::ranges::find(outputs, 0u, &Dxbc::SignatureElement::reg);
   if (color == outputs.end())
      return {};
   const auto clamped = Luma::Shaders::Patching::ClampOutput0(std::span(program->data).subspan(HEADER_SIZE), Luma::Shaders::Patching::OutputClamp::Saturate, color->mask);
   if (!clamped)
      return {};
   program->data.resize(HEADER_SIZE);
   program->data.insert(program->data.end(), clamped->begin(), clamped->end());
   const uint32_t length = uint32_t(program->data.size() / sizeof(uint32_t));
   std::memcpy(program->data.data() + sizeof(uint32_t), &length, sizeof(length));
   error->clear();
   return Dxbc::WriteChunks(chunks);
}
} // namespace OutputClamp
