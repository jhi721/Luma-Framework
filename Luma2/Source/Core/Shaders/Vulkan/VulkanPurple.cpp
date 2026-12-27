#if DEVELOPMENT
#include "Shaders/Vulkan/VulkanPurple.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>

#include "Log/Log.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"

namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
namespace {
using namespace Spirv;

constexpr uint32_t FRAGMENT = 4, OUTPUT = 3, DIMENSION_BUFFER = 5;
constexpr std::array<float, 4> PURPLE = {1.f, 0.f, 1.f, 1.f};

struct Made
{
   std::shared_ptr<const CompiledShader> compiled;
   std::string error;
};

std::mutex mutex; // Never held with another lock
std::map<std::pair<uint32_t, ShaderStage>, Made> made_shaders;
std::unordered_map<uint32_t, std::string> errors;

struct Type
{
   uint32_t op = 0;
   std::span<const uint32_t> operands; // After the result id
};
} // namespace

std::expected<std::vector<uint32_t>, std::string> MakePurple(std::span<const uint32_t> words, ShaderStage stage)
{
   const auto cut_short = [] { return std::unexpected(std::string("its bytecode couldn't be read")); };
   if (words.size() <= HEADER_WORDS || words[0] != MAGIC)
      return cut_short();
   std::unordered_map<uint32_t, Type> types;
   std::unordered_map<uint32_t, uint32_t> constants; // The integers
   std::unordered_map<uint32_t, std::unordered_map<uint32_t, uint32_t>> decorations;
   std::vector<std::pair<uint32_t, uint32_t>> variables; // Outputs, with the pointer's type
   std::unordered_map<uint32_t, std::span<const uint32_t>> pixel_functions; // With the variables of their interfaces
   std::unordered_map<uint32_t, uint32_t> images; // Loaded ones, with their type
   size_t first_function = 0;
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         return cut_short();
      at = instruction->GetEnd();
      const std::span<const uint32_t> operands = instruction->operands;
      switch (instruction->op)
      {
      case OP_ENTRY_POINT:
         if (operands.size() >= 3 && operands[0] == FRAGMENT)
            pixel_functions[operands[1]] = operands.subspan(std::min(2 + GetString(operands.subspan(2)).size() / sizeof(uint32_t) + 1, operands.size()));
         break;
      case OP_DECORATE:
         if (operands.size() >= 3)
            decorations[operands[0]][operands[1]] = operands[2];
         break;
      case OP_TYPE_FLOAT:
      case OP_TYPE_VECTOR:
      case OP_TYPE_ARRAY:
      case OP_TYPE_POINTER:
      case OP_TYPE_IMAGE:
         if (operands.size() >= 2)
            types[operands[0]] = {instruction->op, operands.subspan(1)};
         break;
      case OP_CONSTANT:
         if (operands.size() >= 3)
            constants[operands[1]] = operands[2];
         break;
      case OP_VARIABLE:
         if (operands.size() >= 3 && operands[2] == OUTPUT)
            variables.push_back({operands[1], operands[0]});
         break;
      case OP_FUNCTION:
         if (first_function == 0)
            first_function = instruction->begin;
         break;
      case OP_LOAD:
         if (operands.size() >= 3 && types.contains(operands[0]) && types[operands[0]].op == OP_TYPE_IMAGE)
            images[operands[1]] = operands[0];
         break;
      default: break;
      }
   }
   if (first_function == 0)
      return cut_short();

   uint32_t bound = words[BOUND_WORD];
   std::vector<uint32_t> declarations; // Before the first function
   const auto get_type = [&](uint32_t id, uint32_t op, size_t operands) -> const Type* {
      const auto it = types.find(id);
      return it != types.end() && it->second.op == op && it->second.operands.size() >= operands ? &it->second : nullptr;
   };
   const auto is_float = [&](uint32_t id) {
      const Type* type = get_type(id, OP_TYPE_FLOAT, 1);
      return type && type->operands.size() == 1 && type->operands[0] == 32;
   };
   const auto add_purple = [&](uint32_t scalar, uint32_t type, uint32_t count, uint32_t first_component) {
      std::vector<uint32_t> values;
      for (uint32_t i = 0; i < count; i++)
      {
         values.push_back(bound++);
         Append(declarations, OP_CONSTANT, {scalar, values.back(), std::bit_cast<uint32_t>(PURPLE[(first_component + i) % 4])});
      }
      if (count == 1)
         return values.front();
      const uint32_t all = bound++;
      Append(declarations, OP_CONSTANT_COMPOSITE, {type, all}, values);
      return all;
   };

   std::vector<std::pair<uint32_t, uint32_t>> stores; // The outputs, with what is written to them
   std::unordered_map<uint32_t, uint32_t> texels; // By the image's type
   if (stage == ShaderStage::Pixel)
   {
      for (const auto& [variable, pointer_type] : variables)
      {
         const std::unordered_map<uint32_t, uint32_t>& decorated = decorations[variable];
         // Another stage's of the module
         if (std::ranges::none_of(pixel_functions, [&](const auto& function) { return std::ranges::contains(function.second, variable); }))
            continue;
         const Type* pointer = get_type(pointer_type, OP_TYPE_POINTER, 2);
         // The second color of a dual source blend is a factor
         if (!pointer || !decorated.contains(LOCATION) || (decorated.contains(INDEX) && decorated.at(INDEX) != 0))
            continue;
         const uint32_t whole = pointer->operands[1];
         const Type* array = get_type(whole, OP_TYPE_ARRAY, 2);
         const uint32_t element = array ? array->operands[0] : whole;
         const Type* vector = get_type(element, OP_TYPE_VECTOR, 2);
         const uint32_t scalar = vector ? vector->operands[0] : element;
         if (!is_float(scalar) || (array && !constants.contains(array->operands[1])))
            continue;
         uint32_t value = add_purple(scalar, element, vector ? vector->operands[1] : 1, decorated.contains(COMPONENT) ? decorated.at(COMPONENT) : 0);
         if (array)
         {
            const uint32_t all = bound++;
            Append(declarations, OP_CONSTANT_COMPOSITE, {whole, all}, std::vector<uint32_t>(constants[array->operands[1]], value));
            value = all;
         }
         stores.push_back({variable, value});
      }
      if (stores.empty())
         return std::unexpected("it writes no color of 32 bit floats");
   }
   else if (stage == ShaderStage::Compute)
   {
      uint32_t vector = 0;
      for (const auto& [image, type] : images)
      {
         const Type& loaded = types[type];
         if (texels.contains(type) || loaded.operands.size() < 2 || loaded.operands[1] == DIMENSION_BUFFER || !is_float(loaded.operands[0]))
            continue;
         const uint32_t scalar = loaded.operands[0];
         if (texels.empty())
         {
            const auto found = std::ranges::find_if(types, [&](const auto& entry) { return entry.second.op == OP_TYPE_VECTOR && entry.second.operands[0] == scalar && entry.second.operands[1] == 4; });
            vector = found != types.end() ? found->first : bound++;
            if (found == types.end())
               Append(declarations, OP_TYPE_VECTOR, {vector, scalar, 4});
         }
         texels[type] = texels.empty() ? add_purple(scalar, vector, 4, 0) : texels.begin()->second; // One float type of 32 bits at most
      }
   }
   else
      return std::unexpected("only pixel and compute shaders write colors");

   std::vector<uint32_t> patched(words.begin(), words.begin() + HEADER_WORDS);
   bool changed = false;
   std::span<const uint32_t> written; // The interface of the pixel shader it's in
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const Instruction instruction = *ReadInstruction(words, at);
      const std::span<const uint32_t> operands = instruction.operands;
      if (instruction.begin == first_function)
         patched.insert(patched.end(), declarations.begin(), declarations.end());
      if (instruction.op == OP_FUNCTION && operands.size() >= 2)
         written = pixel_functions.contains(operands[1]) ? pixel_functions[operands[1]] : std::span<const uint32_t>();
      else if (instruction.op == OP_RETURN)
      {
         for (const auto& [variable, value] : stores)
         {
            if (!std::ranges::contains(written, variable))
               continue;
            Append(patched, OP_STORE, {variable, value});
            changed = true;
         }
      }
      patched.insert(patched.end(), words.begin() + instruction.begin, words.begin() + instruction.GetEnd());
      if (instruction.op == OP_IMAGE_WRITE && operands.size() >= 3 && images.contains(operands[0]) && texels.contains(images[operands[0]]))
      {
         patched[patched.size() - operands.size() + 2] = texels[images[operands[0]]];
         changed = true;
      }
      at = instruction.GetEnd();
   }
   if (!changed)
      return std::unexpected(stage == ShaderStage::Pixel ? "it never returns" : "it writes no image of floats");
   patched[BOUND_WORD] = bound;
   return patched;
}

std::shared_ptr<const CompiledShader> GetPurple(const Database::Shader& shader, ShaderStage stage)
{
   if (!shader.draw_purple.load(std::memory_order_relaxed) || (stage != ShaderStage::Pixel && stage != ShaderStage::Compute))
      return nullptr;
   std::scoped_lock lock(mutex);
   const auto [it, added] = made_shaders.try_emplace({shader.hash, stage});
   if (added)
   {
      if (const std::expected<std::vector<uint32_t>, std::string> words = MakePurple(GetWords(shader.bytecode.Read()), stage))
      {
         const auto bytes = std::span(reinterpret_cast<const uint8_t*>(words->data()), words->size() * sizeof(uint32_t));
         it->second.compiled = std::make_shared<const CompiledShader>(CompiledShader{.bytecode = {bytes.begin(), bytes.end()}, .is_patch = true});
      }
      else
      {
         it->second.error = std::format("it can't run purple: {}", words.error());
         Log::Warning("Trace: shader 0x{:08X} can't run purple: {}", shader.hash, words.error());
      }
   }
   if (!it->second.error.empty())
      errors[shader.hash] = it->second.error;
   return it->second.compiled;
}

bool IsPurple(uint32_t hash)
{
   const Database::Shader* shader = Database::Find(hash);
   return shader && shader->draw_purple;
}

void SetPurpleError(uint32_t hash, std::string error)
{
   std::scoped_lock lock(mutex);
   if (error.empty())
      errors.erase(hash);
   else
      errors[hash] = std::move(error);
}

std::string GetPurpleError(uint32_t hash)
{
   std::scoped_lock lock(mutex);
   const auto it = errors.find(hash);
   return it != errors.end() ? it->second : std::string();
}
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
#endif
