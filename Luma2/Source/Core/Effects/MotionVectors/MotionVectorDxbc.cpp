#include "Effects/MotionVectors/MotionVectorDxbc.hpp"

#include <algorithm>
#include <unordered_map>

#include "Shaders/ShaderContainer.hpp"

namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace Dxbc {
namespace {
// Offsets of the chunks after it
struct ContainerHeader
{
   char format_name[4];
   uint8_t checksum[16];
   uint32_t version;
   uint32_t file_size;
   uint32_t chunk_count;
};

static_assert(sizeof(ContainerHeader) == 32);

uint32_t ReadChunkOffset(const uint8_t* code, uint32_t index)
{
   uint32_t offset;
   std::memcpy(&offset, code + sizeof(ContainerHeader) + index * sizeof(uint32_t), sizeof(offset));
   return offset;
}

bool IsDeclaration(D3D10_SB_OPCODE_TYPE opcode)
{
   switch (opcode)
   {
   case D3D10_SB_OPCODE_DCL_RESOURCE:
   case D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER:
   case D3D10_SB_OPCODE_DCL_SAMPLER:
   case D3D10_SB_OPCODE_DCL_INDEX_RANGE:
   case D3D10_SB_OPCODE_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY:
   case D3D10_SB_OPCODE_DCL_GS_INPUT_PRIMITIVE:
   case D3D10_SB_OPCODE_DCL_MAX_OUTPUT_VERTEX_COUNT:
   case D3D10_SB_OPCODE_DCL_INPUT:
   case D3D10_SB_OPCODE_DCL_INPUT_SGV:
   case D3D10_SB_OPCODE_DCL_INPUT_SIV:
   case D3D10_SB_OPCODE_DCL_INPUT_PS:
   case D3D10_SB_OPCODE_DCL_INPUT_PS_SGV:
   case D3D10_SB_OPCODE_DCL_INPUT_PS_SIV:
   case D3D10_SB_OPCODE_DCL_OUTPUT:
   case D3D10_SB_OPCODE_DCL_OUTPUT_SGV:
   case D3D10_SB_OPCODE_DCL_OUTPUT_SIV:
   case D3D10_SB_OPCODE_DCL_TEMPS:
   case D3D10_SB_OPCODE_DCL_INDEXABLE_TEMP:
   case D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS:
   case D3D11_SB_OPCODE_DCL_STREAM:
   case D3D11_SB_OPCODE_DCL_FUNCTION_BODY:
   case D3D11_SB_OPCODE_DCL_FUNCTION_TABLE:
   case D3D11_SB_OPCODE_DCL_INTERFACE:
   case D3D11_SB_OPCODE_DCL_INPUT_CONTROL_POINT_COUNT:
   case D3D11_SB_OPCODE_DCL_OUTPUT_CONTROL_POINT_COUNT:
   case D3D11_SB_OPCODE_DCL_TESS_DOMAIN:
   case D3D11_SB_OPCODE_DCL_TESS_PARTITIONING:
   case D3D11_SB_OPCODE_DCL_TESS_OUTPUT_PRIMITIVE:
   case D3D11_SB_OPCODE_DCL_HS_MAX_TESSFACTOR:
   case D3D11_SB_OPCODE_DCL_HS_FORK_PHASE_INSTANCE_COUNT:
   case D3D11_SB_OPCODE_DCL_HS_JOIN_PHASE_INSTANCE_COUNT:
   case D3D11_SB_OPCODE_DCL_THREAD_GROUP:
   case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED:
   case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_RAW:
   case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_STRUCTURED:
   case D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_RAW:
   case D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_STRUCTURED:
   case D3D11_SB_OPCODE_DCL_RESOURCE_RAW:
   case D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED:
   case D3D11_SB_OPCODE_DCL_GS_INSTANCE_COUNT:
      return true;
   default: return false;
   }
}
} // namespace

bool ReadChunks(const uint8_t* code, size_t size, std::vector<Chunk>* chunks)
{
   if (size < sizeof(ContainerHeader) || std::memcmp(code, "DXBC", 4) != 0)
      return false;
   const auto* header = reinterpret_cast<const ContainerHeader*>(code);
   if (header->file_size != size || sizeof(ContainerHeader) + size_t(header->chunk_count) * sizeof(uint32_t) > size)
      return false;
   for (uint32_t i = 0; i < header->chunk_count; i++)
   {
      const size_t offset = ReadChunkOffset(code, i);
      if (offset + 8 > size)
         return false;
      uint32_t fourcc, chunk_size;
      std::memcpy(&fourcc, code + offset, 4);
      std::memcpy(&chunk_size, code + offset + 4, 4);
      if (offset + 8 + chunk_size > size)
         return false;
      chunks->push_back({fourcc, std::vector<uint8_t>(code + offset + 8, code + offset + 8 + chunk_size)});
   }
   return true;
}

Chunk* FindChunk(std::vector<Chunk>* chunks, uint32_t fourcc, uint32_t alternative)
{
   const auto chunk = std::ranges::find_if(*chunks, [&](const Chunk& chunk) { return chunk.fourcc == fourcc || chunk.fourcc == alternative; });
   return chunk != chunks->end() ? &*chunk : nullptr;
}

std::vector<uint8_t> WriteChunks(const std::vector<Chunk>& chunks)
{
   size_t size = sizeof(ContainerHeader) + chunks.size() * sizeof(uint32_t);
   for (const Chunk& chunk : chunks)
      size += 8 + chunk.data.size();
   std::vector<uint8_t> code(size);
   auto* header = reinterpret_cast<ContainerHeader*>(code.data());
   std::memcpy(header->format_name, "DXBC", 4);
   header->version = 1;
   header->file_size = uint32_t(size);
   header->chunk_count = uint32_t(chunks.size());
   size_t offset = sizeof(ContainerHeader) + chunks.size() * sizeof(uint32_t);
   for (size_t i = 0; i < chunks.size(); i++)
   {
      const uint32_t chunk_offset = uint32_t(offset);
      std::memcpy(code.data() + sizeof(ContainerHeader) + i * sizeof(uint32_t), &chunk_offset, sizeof(chunk_offset));
      const uint32_t chunk_size = uint32_t(chunks[i].data.size());
      std::memcpy(code.data() + offset, &chunks[i].fourcc, 4);
      std::memcpy(code.data() + offset + 4, &chunk_size, 4);
      std::memcpy(code.data() + offset + 8, chunks[i].data.data(), chunk_size);
      offset += 8 + chunk_size;
   }
   Shaders::Container::Sign(code);
   return code;
}

bool ReadSignature(const std::vector<uint8_t>& data, std::vector<SignatureElement>* elements)
{
   if (data.size() < 8)
      return false;
   uint32_t count, first;
   std::memcpy(&count, data.data(), 4);
   std::memcpy(&first, data.data() + 4, 4);
   if (first != 8 || 8 + size_t(count) * 24 > data.size())
      return false;
   for (uint32_t i = 0; i < count; i++)
   {
      const uint8_t* entry = data.data() + 8 + i * 24;
      uint32_t values[5];
      std::memcpy(values, entry, sizeof(values));
      const auto name_end = std::find(data.begin() + std::min<size_t>(values[0], data.size()), data.end(), uint8_t(0));
      if (values[0] >= data.size() || name_end == data.end())
         return false;
      elements->push_back({std::string(data.begin() + values[0], name_end), values[1], values[2], values[3], values[4], entry[20], entry[21]});
   }
   return true;
}

std::vector<uint8_t> WriteSignature(const std::vector<SignatureElement>& elements)
{
   std::vector<uint8_t> data(8 + elements.size() * 24);
   const uint32_t header[2] = {uint32_t(elements.size()), 8};
   std::memcpy(data.data(), header, sizeof(header));
   std::unordered_map<std::string, uint32_t> name_offsets;
   for (size_t i = 0; i < elements.size(); i++)
   {
      const SignatureElement& element = elements[i];
      auto [name, added] = name_offsets.try_emplace(element.name, uint32_t(data.size()));
      if (added)
         data.insert(data.end(), element.name.c_str(), element.name.c_str() + element.name.size() + 1);
      const uint32_t values[5] = {name->second, element.semantic_index, element.system_value, element.component_type, element.reg};
      std::memcpy(data.data() + 8 + i * 24, values, sizeof(values));
      data[8 + i * 24 + 20] = element.mask;
      data[8 + i * 24 + 21] = element.rw_mask;
   }
   data.resize((data.size() + 3) & ~size_t(3), 0xAB); // fxc pads the names with 0xAB
   return data;
}

bool SplitInstructions(const std::vector<uint32_t>& tokens, std::vector<Instruction>* instructions)
{
   if (tokens.size() < 2 || tokens[1] != tokens.size())
      return false;
   size_t i = 2;
   while (i < tokens.size())
   {
      const D3D10_SB_OPCODE_TYPE opcode = DECODE_D3D10_SB_OPCODE_TYPE(tokens[i]);
      const size_t length = opcode == D3D10_SB_OPCODE_CUSTOMDATA ? (i + 1 < tokens.size() ? tokens[i + 1] : 0) : DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(tokens[i]);
      if (length == 0 || i + length > tokens.size())
         return false;
      instructions->push_back({i, length, opcode});
      i += length;
   }
   return true;
}

size_t FindLastDeclaration(const std::vector<Instruction>& instructions, size_t first_body, std::initializer_list<D3D10_SB_OPCODE_TYPE> opcodes)
{
   size_t last = first_body;
   for (size_t i = 0; i < first_body; i++)
   {
      if (std::ranges::find(opcodes, instructions[i].opcode) != opcodes.end())
         last = i;
   }
   return last;
}

size_t FindLastTargetDeclaration(const std::vector<uint32_t>& tokens, const std::vector<Instruction>& instructions, size_t first_body)
{
   size_t last_target = first_body;
   for (size_t i = 0; i < first_body; i++)
   {
      if (instructions[i].opcode == D3D10_SB_OPCODE_DCL_OUTPUT && DECODE_D3D10_SB_OPERAND_TYPE(tokens[instructions[i].begin + 1]) == D3D10_SB_OPERAND_TYPE_OUTPUT)
         last_target = i;
   }
   return last_target;
}

bool ReadProgram(const Chunk& program, std::vector<uint32_t>* tokens, std::vector<Instruction>* instructions, size_t* first_body)
{
   if (program.data.size() % 4 != 0)
      return false;
   tokens->resize(program.data.size() / 4);
   std::memcpy(tokens->data(), program.data.data(), program.data.size());
   if (!SplitInstructions(*tokens, instructions))
      return false;
   *first_body = size_t(std::ranges::find_if(*instructions, [](const Instruction& instruction) { return instruction.opcode != D3D10_SB_OPCODE_CUSTOMDATA && !IsDeclaration(instruction.opcode); }) -
      instructions->begin());
   return true;
}

uint32_t ConstantBufferBytes(const uint8_t* code, size_t size, uint32_t slot)
{
   std::vector<Chunk> chunks;
   if (!ReadChunks(code, size, &chunks))
      return 0;
   const Chunk* const program = FindChunk(&chunks, FourCC("SHEX"), FourCC("SHDR"));
   std::vector<uint32_t> tokens;
   std::vector<Instruction> instructions;
   size_t first_body;
   if (!program || !ReadProgram(*program, &tokens, &instructions, &first_body))
      return 0;
   // Operand token, slot, size (SM5's 3D form, with the space, isn't used below SM5.1)
   uint32_t declared = 0;
   bool immediate_indexed = false;
   for (size_t i = 0; i < first_body; i++)
   {
      const Instruction& instruction = instructions[i];
      if (instruction.opcode == D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER && instruction.length == 4 && tokens[instruction.begin + 2] == slot)
      {
         declared = tokens[instruction.begin + 3] * 16;
         immediate_indexed = DECODE_D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN(tokens[instruction.begin]) == D3D10_SB_CONSTANT_BUFFER_IMMEDIATE_INDEXED;
      }
   }
   if (declared == 0 || !immediate_indexed)
      return declared;
   uint32_t rows = 1;
   bool relative = false;
   for (size_t i = first_body; i < instructions.size() && !relative; i++)
   {
      const bool walked = WalkOperands(tokens, instructions[i], [&](size_t token_position, size_t index_position) {
            const uint32_t token = tokens[token_position];
            if (DECODE_D3D10_SB_OPERAND_TYPE(token) != D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER || index_position == NO_INDEX || tokens[index_position] != slot)
               return true;
            if (DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(token) != D3D10_SB_OPERAND_INDEX_2D || DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, token) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
               relative = true;
            else
               rows = (std::max)(rows, tokens[index_position + 1] + 1);
            return true; });
      relative |= !walked;
   }
   return relative ? declared : (std::min)(declared, rows * 16);
}

bool ReadsConstantRow(const uint8_t* code, size_t size, uint32_t slot, uint32_t row, bool relative_base)
{
   std::vector<Chunk> chunks;
   if (!ReadChunks(code, size, &chunks))
      return false;
   const Chunk* const program = FindChunk(&chunks, FourCC("SHEX"), FourCC("SHDR"));
   std::vector<uint32_t> tokens;
   std::vector<Instruction> instructions;
   size_t first_body;
   if (!program || !ReadProgram(*program, &tokens, &instructions, &first_body))
      return false;
   bool reads = false;
   for (size_t i = first_body; i < instructions.size() && !reads; i++)
      WalkOperands(tokens, instructions[i], [&](size_t token_position, size_t index_position) {
            const uint32_t token = tokens[token_position];
            const auto representation = DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, token);
            reads |= DECODE_D3D10_SB_OPERAND_TYPE(token) == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER && index_position != NO_INDEX && tokens[index_position] == slot &&
                     DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(token) == D3D10_SB_OPERAND_INDEX_2D &&
                     (representation == D3D10_SB_OPERAND_INDEX_IMMEDIATE32 || (relative_base && representation == D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE)) &&
                     tokens[index_position + 1] == row;
            return true; });
   return reads;
}

bool GetPositionConstantDependencies(const uint8_t* code, size_t size, uint32_t slot, PositionConstantDependencies* position_dependencies)
{
   std::vector<Chunk> chunks;
   if (!ReadChunks(code, size, &chunks))
      return false;
   const Chunk* const program = FindChunk(&chunks, FourCC("SHEX"), FourCC("SHDR"));
   const Chunk* const output_signature = FindChunk(&chunks, FourCC("OSGN"));
   std::vector<SignatureElement> outputs;
   std::vector<uint32_t> tokens;
   std::vector<Instruction> instructions;
   size_t first_body;
   if (!program || !output_signature || !ReadSignature(output_signature->data, &outputs) || !ReadProgram(*program, &tokens, &instructions, &first_body))
      return false;
   const auto position = std::ranges::find_if(outputs, [](const SignatureElement& element) { return element.system_value == 1; }); // D3D_NAME_POSITION
   if (position == outputs.end())
      return false;

   // Per temp and output component
   std::unordered_map<uint64_t, std::array<PositionConstantDependencies, 4>> dependencies;
   const auto key = [](D3D10_SB_OPERAND_TYPE type, uint32_t index) { return (uint64_t(type) << 32) | index; };
   for (size_t i = first_body; i < instructions.size(); i++)
   {
      PositionConstantDependencies sources;
      std::vector<std::pair<uint64_t, uint32_t>> destinations; // Register and its written components mask
      bool readable = WalkOperands(tokens, instructions[i], [&](size_t token_position, size_t index_position) {
            const uint32_t token = tokens[token_position];
            const D3D10_SB_OPERAND_TYPE type = DECODE_D3D10_SB_OPERAND_TYPE(token);
            if (type == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER)
            {
               if (index_position != NO_INDEX && tokens[index_position] == slot)
               {
                  const bool immediate_row = DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(token) == D3D10_SB_OPERAND_INDEX_2D && DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, token) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32;
                  const uint32_t row = tokens[index_position + 1];
                  if (immediate_row && row < PositionConstantDependencies::MAX_ROWS)
                  {
                     sources.rows.set(row);
                  }
                  else
                  {
                     sources.untracked = true;
                  }
               }
               return true;
            }
            // Not tracked (indexable temps): they could hold anything
            if (type == D3D10_SB_OPERAND_TYPE_INDEXABLE_TEMP)
            {
               sources.untracked = true;
               return true;
            }
            if (type != D3D10_SB_OPERAND_TYPE_TEMP && type != D3D10_SB_OPERAND_TYPE_OUTPUT)
               return true;
            if (index_position == NO_INDEX)
               return false;
            const uint64_t reg = key(type, tokens[index_position]);
            const auto mode = DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(token);
            if (mode == D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE)
            {
               destinations.emplace_back(reg, DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(token) >> 4);
               return true;
            }
            const auto found = dependencies.find(reg);
            if (found == dependencies.end())
               return true;
            for (uint32_t component = 0; component < 4; component++)
            {
               const uint32_t selected = (mode == D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE ? DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(token) : DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(token, component));
               sources |= found->second[selected];
            }
            return true; });
      if (!readable)
         return false;
      for (const auto& [reg, mask] : destinations)
      {
         auto& components = dependencies[reg];
         for (uint32_t component = 0; component < 4; component++)
         {
            if (mask & (1u << component))
               components[component] = sources;
         }
      }
   }
   const auto found = dependencies.find(key(D3D10_SB_OPERAND_TYPE_OUTPUT, position->reg));
   if (found == dependencies.end())
      return false;
   *position_dependencies = {};
   for (const PositionConstantDependencies& component : found->second)
      *position_dependencies |= component;
   return true;
}

bool PositionDependsOnlyOnConstantRows(const uint8_t* code, size_t size, uint32_t slot, uint32_t first_row, uint32_t last_row)
{
   PositionConstantDependencies dependencies;
   if (!GetPositionConstantDependencies(code, size, slot, &dependencies) || dependencies.untracked)
      return false;
   std::bitset<PositionConstantDependencies::MAX_ROWS> range;
   for (uint32_t row = first_row; row <= last_row && row < PositionConstantDependencies::MAX_ROWS; row++)
   {
      range.set(row);
   }
   return (dependencies.rows & range).any() && (dependencies.rows & ~range).none();
}

void WriteProgram(std::vector<uint32_t>* tokens, Chunk* program)
{
   (*tokens)[1] = uint32_t(tokens->size());
   program->data.resize(tokens->size() * 4);
   std::memcpy(program->data.data(), tokens->data(), program->data.size());
}
} // namespace Dxbc
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
