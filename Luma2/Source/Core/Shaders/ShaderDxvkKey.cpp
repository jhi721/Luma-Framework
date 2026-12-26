#include "Shaders/ShaderDxvkKey.hpp"

#include <algorithm>
#include <optional>

#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"

namespace Luma::Shaders::DxvkKey {
std::string_view Find(std::span<const uint8_t> bytecode)
{
   const std::span<const uint32_t> words = Spirv::GetWords(bytecode);
   // It's the source file: "%1 = OpString "fs.<hash>"", "OpSource Unknown 0 %1". Strings come before the source that names them.
   std::optional<Spirv::Instruction> string;
   for (size_t at = Spirv::HEADER_WORDS; at < words.size();)
   {
      const std::optional<Spirv::Instruction> instruction = Spirv::ReadInstruction(words, at);
      if (!instruction || instruction->op == Spirv::OP_FUNCTION)
         break;
      at = instruction->GetEnd();
      if (instruction->op == Spirv::OP_STRING && instruction->operands.size() > 1 && !string)
         string = instruction;
      if (instruction->op != Spirv::OP_SOURCE)
         continue;
      if (!string || instruction->operands.size() < 3 || instruction->operands[2] != string->operands[0])
         break;
      const std::string_view text = Spirv::GetString(string->operands.subspan(1));
      return !text.empty() && Match(text) == text.size() ? text : std::string_view();
   }
   return {};
}

std::string GetDefine(std::string_view key)
{
   std::string define = "_" + std::string(key);
   std::ranges::replace(define, '.', '_');
   return define;
}
} // namespace Luma::Shaders::DxvkKey
