#pragma once

#include <array>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include <d3d11TokenizedProgramFormat.hpp>

// Reading and rewriting whole SM4/SM5 containers: chunks, input and output signatures and the program's tokens. The bytecode
// patcher (Shaders::Patching) swaps the program of a shader whose signatures stay; the motion vector patches add inputs and
// outputs, so they rewrite the signatures too (Shaders::Container only reads them).
namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace Dxbc {
constexpr uint32_t FourCC(const char (&name)[5])
{
   return uint32_t(uint8_t(name[0])) | (uint32_t(uint8_t(name[1])) << 8) | (uint32_t(uint8_t(name[2])) << 16) | (uint32_t(uint8_t(name[3])) << 24);
}

struct Chunk
{
   uint32_t fourcc;
   std::vector<uint8_t> data;
};

bool ReadChunks(const uint8_t* code, size_t size, std::vector<Chunk>* chunks);

// The first chunk with the code (or the alternative one: the program is SHEX or SHDR), or null
Chunk* FindChunk(std::vector<Chunk>* chunks, uint32_t fourcc, uint32_t alternative = 0);

// A new container (sizes, offsets, checksum)
std::vector<uint8_t> WriteChunks(const std::vector<Chunk>& chunks);

// An ISGN/OSGN element (24 bytes each, names after them)
struct SignatureElement
{
   std::string name;
   uint32_t semantic_index;
   uint32_t system_value;
   uint32_t component_type;
   uint32_t reg;
   uint8_t mask;
   uint8_t rw_mask; // Components used (inputs) or never written (outputs)
};

bool ReadSignature(const std::vector<uint8_t>& data, std::vector<SignatureElement>* elements);

std::vector<uint8_t> WriteSignature(const std::vector<SignatureElement>& elements);

struct Instruction
{
   size_t begin;
   size_t length;
   D3D10_SB_OPCODE_TYPE opcode;
};

// Splits the SHEX/SHDR tokens after the version and length into instructions (length from the opcode token, or the second token
// for custom data). False if the lengths don't add up.
bool SplitInstructions(const std::vector<uint32_t>& tokens, std::vector<Instruction>* instructions);

// WalkOperand's `first_index_position` when the first index has no immediate part (or the operand no index)
constexpr size_t NO_INDEX = SIZE_MAX;

// Calls "visit(operand_token_position, first_index_position)" on the operand at `i` and on its relative index operands (which
// follow it). Returns the position after the operand, or 0 for unhandled encodings (64 bit immediates and indices).
template <typename Visit>
size_t WalkOperand(const std::vector<uint32_t>& tokens, size_t i, size_t end, Visit&& visit)
{
   if (i >= end)
      return 0;
   const size_t token_position = i;
   const uint32_t token = tokens[i++];
   // Extended operand tokens (modifiers, min precision) chain via their top bit
   for (uint32_t extended = token; DECODE_IS_D3D10_SB_OPERAND_EXTENDED(extended); extended = tokens[i++])
   {
      if (i >= end)
         return 0;
   }
   const D3D10_SB_OPERAND_TYPE type = DECODE_D3D10_SB_OPERAND_TYPE(token);
   if (type == D3D10_SB_OPERAND_TYPE_IMMEDIATE64)
      return 0;
   if (type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32)
   {
      i += DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(token) == D3D10_SB_OPERAND_4_COMPONENT ? 4 : 1;
      return i <= end ? i : 0;
   }
   size_t first_index_position = NO_INDEX;
   const uint32_t dimensions = DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(token);
   for (uint32_t dimension = 0; dimension < dimensions; dimension++)
   {
      const D3D10_SB_OPERAND_INDEX_REPRESENTATION representation = DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(dimension, token);
      if (representation == D3D10_SB_OPERAND_INDEX_IMMEDIATE32 || representation == D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE)
      {
         if (dimension == 0)
            first_index_position = i;
         i++;
      }
      if (representation == D3D10_SB_OPERAND_INDEX_RELATIVE || representation == D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE)
      {
         i = WalkOperand(tokens, i, end, visit);
         if (i == 0)
            return 0;
      }
      else if (representation != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
      {
         return 0;
      }
      if (i > end)
         return 0;
   }
   if (!visit(token_position, first_index_position))
      return 0;
   return i;
}

// Calls `visit` on every operand of a body instruction. False if its operands don't exactly fill it.
template <typename Visit>
bool WalkOperands(const std::vector<uint32_t>& tokens, const Instruction& instruction, Visit&& visit)
{
   const size_t end = instruction.begin + instruction.length;
   size_t i = instruction.begin + 1;
   // Extended opcode tokens (sample offsets, resource dimension/return type)
   for (uint32_t extended = tokens[instruction.begin]; DECODE_IS_D3D10_SB_OPCODE_EXTENDED(extended); extended = tokens[i++])
   {
      if (i >= end)
         return false;
   }
   while (i < end)
   {
      i = WalkOperand(tokens, i, end, visit);
      if (i == 0)
         return false;
   }
   return i == end;
}

// Operand tokens for the instructions added here
constexpr uint32_t RegisterOperand(D3D10_SB_OPERAND_TYPE type)
{
   return ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(type) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) | ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
}

constexpr uint32_t Destination(D3D10_SB_OPERAND_TYPE type, uint32_t mask)
{
   return RegisterOperand(type) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(mask);
}

constexpr uint32_t Source(D3D10_SB_OPERAND_TYPE type, uint32_t x, uint32_t y, uint32_t z, uint32_t w)
{
   return RegisterOperand(type) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(x, y, z, w);
}

constexpr uint32_t Opcode(D3D10_SB_OPCODE_TYPE type, uint32_t length, bool saturate = false)
{
   return ENCODE_D3D10_SB_OPCODE_TYPE(type) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(length) | ENCODE_D3D10_SB_INSTRUCTION_SATURATE(saturate);
}

constexpr uint32_t MASK_XY = D3D10_SB_OPERAND_4_COMPONENT_MASK_X | D3D10_SB_OPERAND_4_COMPONENT_MASK_Y;
constexpr uint32_t MASK_XYW = MASK_XY | D3D10_SB_OPERAND_4_COMPONENT_MASK_W;

// Copies the version, length and declaration tokens with `added_temps` more temps (`first_temp` gets the first; a temps
// declaration is appended if none), inserting "after(index)"'s tokens after each declaration so new ones join their group, as
// fxc orders them.
template <typename After>
std::vector<uint32_t> CopyDeclarations(const std::vector<uint32_t>& tokens, const std::vector<Instruction>& instructions, size_t first_body, uint32_t added_temps, uint32_t* first_temp, After&& after)
{
   std::vector<uint32_t> declarations(tokens.begin(), tokens.begin() + 2);
   bool has_temps = false;
   *first_temp = 0;
   for (size_t i = 0; i < first_body; i++)
   {
      const Instruction& instruction = instructions[i];
      const size_t position = declarations.size();
      declarations.insert(declarations.end(), tokens.begin() + instruction.begin, tokens.begin() + instruction.begin + instruction.length);
      if (instruction.opcode == D3D10_SB_OPCODE_DCL_TEMPS)
      {
         *first_temp = declarations[position + 1];
         declarations[position + 1] += added_temps;
         has_temps = true;
      }
      const std::vector<uint32_t> added = after(i);
      declarations.insert(declarations.end(), added.begin(), added.end());
   }
   if (!has_temps)
      declarations.insert(declarations.end(), {ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_DCL_TEMPS) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(2), added_temps});
   return declarations;
}

// Index of the last declaration with one of the opcodes, or `first_body` if none
size_t FindLastDeclaration(const std::vector<Instruction>& instructions, size_t first_body, std::initializer_list<D3D10_SB_OPCODE_TYPE> opcodes);

// The last color target's declaration the added targets go after, `first_body` without one: a depth output (oDepth) declared after
// it stays after them
size_t FindLastTargetDeclaration(const std::vector<uint32_t>& tokens, const std::vector<Instruction>& instructions, size_t first_body);

// The program's tokens, split into instructions, and the index of the first one past the declarations; false on a broken length
bool ReadProgram(const Chunk& program, std::vector<uint32_t>* tokens, std::vector<Instruction>* instructions, size_t* first_body);

// Bytes of constant buffer `slot` the shader reads: up to its highest row read if it's only indexed by immediates, else its
// declaration's size (in float4s, which covers indexed reads; also what some translators, e.g. dgVoodoo's, declare for every
// buffer). 0 if it isn't declared (or the bytecode can't be read).
uint32_t ConstantBufferBytes(const uint8_t* code, size_t size, uint32_t slot);

// Whether the shader reads row `row` of constant buffer `slot` by an immediate index (unlike `ConstantBufferBytes`, it tells which
// rows a shader declaring the whole buffer uses, e.g. a skinned vertex shader's world matrix past its relatively indexed bones).
// `relative_base`: also as the base of a relative index (`cb4[r0.x + row]`, an array starting there, e.g. a bone palette).
bool ReadsConstantRow(const uint8_t* code, size_t size, uint32_t slot, uint32_t row, bool relative_base = false);

// What a vertex shader's SV_Position depends on in constant buffer `slot`: the rows read by an immediate index, and whether it also
// depends on something untracked there (a relative index, an indexable temp). Data flow through temps, each written component
// taking every source operand's dependencies (control flow ignored, so it errs on more dependencies).
struct PositionConstantDependencies
{
   static constexpr uint32_t MAX_ROWS = 4096; // D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT
   std::bitset<MAX_ROWS> rows;
   bool untracked = false;

   PositionConstantDependencies& operator|=(const PositionConstantDependencies& other)
   {
      rows |= other.rows;
      untracked |= other.untracked;
      return *this;
   }
};

// False if the bytecode can't be read or has no SV_Position
bool GetPositionConstantDependencies(const uint8_t* code, size_t size, uint32_t slot, PositionConstantDependencies* position_dependencies);

// Whether the vertex shader's SV_Position depends on rows `first_row` to `last_row` of constant buffer `slot` and on no other row
// of it (e.g. projects through the view projection alone, its vertices already in camera space). False if the bytecode can't be
// read.
bool PositionDependsOnlyOnConstantRows(const uint8_t* code, size_t size, uint32_t slot, uint32_t first_row, uint32_t last_row);

// The patched tokens as the program, with their length token set
void WriteProgram(std::vector<uint32_t>* tokens, Chunk* program);
} // namespace Dxbc
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
