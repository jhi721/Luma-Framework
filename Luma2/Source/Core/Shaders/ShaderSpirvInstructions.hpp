#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

// SPIR-V's words, for what reads or changes a module
namespace Luma {
namespace Shaders {
namespace Spirv {
inline constexpr uint32_t MAGIC = 0x07230203;
inline constexpr size_t HEADER_WORDS = 5;
inline constexpr size_t BOUND_WORD = 3; // All ids are below it

enum Op : uint32_t
{
   OP_SOURCE = 3,
   OP_NAME = 5,
   OP_MEMBER_NAME = 6,
   OP_STRING = 7,
   OP_EXT_INST_IMPORT = 11,
   OP_EXT_INST = 12,
   OP_MEMORY_MODEL = 14,
   OP_ENTRY_POINT = 15,
   OP_CAPABILITY = 17,
   OP_TYPE_VOID = 19,
   OP_TYPE_BOOL = 20,
   OP_TYPE_INT = 21,
   OP_TYPE_FLOAT = 22,
   OP_TYPE_VECTOR = 23,
   OP_TYPE_MATRIX = 24,
   OP_TYPE_IMAGE = 25,
   OP_TYPE_SAMPLER = 26,
   OP_TYPE_SAMPLED_IMAGE = 27,
   OP_TYPE_ARRAY = 28,
   OP_TYPE_RUNTIME_ARRAY = 29,
   OP_TYPE_STRUCT = 30,
   OP_TYPE_POINTER = 32,
   OP_CONSTANT = 43,
   OP_CONSTANT_COMPOSITE = 44,
   OP_SPEC_CONSTANT = 50,
   OP_FUNCTION = 54,
   OP_FUNCTION_END = 56,
   OP_VARIABLE = 59,
   OP_LOAD = 61,
   OP_STORE = 62,
   OP_ACCESS_CHAIN = 65,
   OP_DECORATE = 71,
   OP_MEMBER_DECORATE = 72,
   OP_VECTOR_SHUFFLE = 79,
   OP_COMPOSITE_CONSTRUCT = 80,
   OP_COMPOSITE_EXTRACT = 81,
   OP_IMAGE_WRITE = 99,
   OP_F_CONVERT = 115,
   OP_F_ADD = 129,
   OP_F_SUB = 131,
   OP_F_MUL = 133,
   OP_F_DIV = 136,
   OP_RETURN = 253,
};

enum Decoration : uint32_t
{
   BUFFER_BLOCK = 3,
   ROW_MAJOR = 4,
   ARRAY_STRIDE = 6,
   MATRIX_STRIDE = 7,
   BUILT_IN = 11,
   NON_WRITABLE = 24,
   LOCATION = 30,
   COMPONENT = 31,
   INDEX = 32,
   BINDING = 33,
   DESCRIPTOR_SET = 34,
   OFFSET = 35,
   PER_VERTEX = 5285,
};

struct Instruction
{
   uint32_t op = 0;
   size_t begin = 0;
   std::span<const uint32_t> operands;

   size_t GetEnd() const { return begin + 1 + operands.size(); }
};

// The one at a word of a module, the first after HEADER_WORDS. Empty if the module is cut short.
inline std::optional<Instruction> ReadInstruction(std::span<const uint32_t> words, size_t at)
{
   const uint32_t count = words[at] >> 16;
   if (count == 0 || at + count > words.size())
      return std::nullopt;
   return Instruction{.op = words[at] & 0xFFFF, .begin = at, .operands = words.subspan(at + 1, count - 1)};
}

// Of the ray tracing pipelines' stages, none of which is a ShaderStage
inline bool IsRayTracing(std::span<const uint32_t> words)
{
   constexpr uint32_t RAY_GENERATION = 5313, CALLABLE = 5318; // Execution models, the others are between them
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction || instruction->op == OP_FUNCTION)
         return false;
      if (instruction->op == OP_ENTRY_POINT)
         return !instruction->operands.empty() && instruction->operands[0] >= RAY_GENERATION && instruction->operands[0] <= CALLABLE;
      at = instruction->GetEnd();
   }
   return false;
}

// The string at the start of `operands`, in the module itself
inline std::string_view GetString(std::span<const uint32_t> operands)
{
   const char* text = reinterpret_cast<const char*>(operands.data());
   return {text, strnlen(text, operands.size_bytes())};
}

inline std::vector<uint32_t> MakeString(std::string_view text)
{
   std::vector<uint32_t> words(text.size() / 4 + 1);
   memcpy(words.data(), text.data(), text.size());
   return words;
}

inline void Append(std::vector<uint32_t>& words, uint32_t op, std::initializer_list<uint32_t> operands, std::span<const uint32_t> more = {})
{
   words.push_back(uint32_t(1 + operands.size() + more.size()) << 16 | op);
   words.insert(words.end(), operands);
   words.insert(words.end(), more.begin(), more.end());
}
} // namespace Spirv
} // namespace Shaders
} // namespace Luma
