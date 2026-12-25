#include "Shaders/ShaderDxvkBindings.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <format>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Resources/ResourceBindings.hpp"
#include "Shaders/ShaderDxvkKey.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderSpirvInstructions.hpp"

namespace Luma::Shaders::DxvkBindings {
namespace {
using Spirv::Append;
using Spirv::Instruction;
using Words = std::vector<uint32_t>;
using Kind = Layout::Kind;
using Error = std::unexpected<std::string>;

constexpr uint32_t REGISTER_SIZE = 16; // A D3D constant's

enum Op : uint32_t
{
   EXTENSION = 10,
   FUNCTION_CALL = 57,
   IN_BOUNDS_ACCESS_CHAIN = 66,
   BITCAST = 124,
   BIT_FIELD_U_EXTRACT = 203,
};

enum Class : uint32_t
{
   UNIFORM_CONSTANT = 0,
   INPUT = 1,
   UNIFORM = 2,
   OUTPUT = 3,
   PUSH_CONSTANT = 9,
   STORAGE_BUFFER = 12,
   PHYSICAL_STORAGE_BUFFER = 5349,
};

enum Capability : uint32_t
{
   RUNTIME_DESCRIPTOR_ARRAY = 5302,
   PHYSICAL_STORAGE_BUFFER_ADDRESSES = 5347,
};

constexpr uint32_t PHYSICAL_STORAGE_BUFFER_64 = 5348; // Addressing model
constexpr uint32_t BLOCK = 2; // Decoration
constexpr uint32_t ALIGNED = 2; // Memory operand
constexpr uint32_t DIMENSION_BUFFER = 5;

uint32_t Get(const Instruction& instruction, size_t operand)
{
   return operand < instruction.operands.size() ? instruction.operands[operand] : 0;
}

std::string_view GetText(const Instruction& instruction, size_t operand)
{
   return operand < instruction.operands.size() ? Spirv::GetString(instruction.operands.subspan(operand)) : std::string_view();
}

void Append(Words& words, std::span<const uint32_t> module, const Instruction& instruction)
{
   words.insert(words.end(), module.begin() + ptrdiff_t(instruction.begin), module.begin() + ptrdiff_t(instruction.GetEnd()));
}

// "s12_Name" for 's': its number, and what follows it
std::optional<std::pair<uint32_t, std::string_view>> ParseRegister(std::string_view name, std::string_view type)
{
   if (!name.starts_with(type))
      return std::nullopt;
   name.remove_prefix(type.size());
   uint32_t number = 0;
   const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), number);
   const std::string_view rest = name.substr(size_t(end - name.data()));
   if (error != std::errc() || (!rest.empty() && rest.front() != '_'))
      return std::nullopt;
   return std::pair(number, rest);
}

// What a module declares ahead of its functions
struct Module
{
   struct Variable
   {
      uint32_t id = 0;
      uint32_t storage = 0;
      uint32_t type = 0; // It points to
   };

   std::map<uint32_t, Instruction> declared; // Types and constants
   std::map<uint32_t, std::string_view> names;
   std::map<std::pair<uint32_t, uint32_t>, std::string_view> member_names;
   std::map<std::pair<uint32_t, uint32_t>, uint32_t> decorations; // By id and decoration
   std::map<std::pair<uint32_t, uint32_t>, uint32_t> offsets; // By struct and member
   std::set<std::pair<uint32_t, uint32_t>> row_major; // The same
   std::vector<Instruction> member_decorations; // Without the offsets
   std::vector<Variable> variables;

   explicit Module(std::span<const uint32_t> words)
   {
      for (size_t at = Spirv::HEADER_WORDS; at < words.size();)
      {
         const std::optional<Instruction> read = Spirv::ReadInstruction(words, at);
         if (!read || read->op == Spirv::OP_FUNCTION)
            break;
         at = read->GetEnd();
         const Instruction& instruction = *read;
         switch (instruction.op)
         {
         case Spirv::OP_NAME: names[Get(instruction, 0)] = GetText(instruction, 1); break;
         case Spirv::OP_MEMBER_NAME: member_names[{Get(instruction, 0), Get(instruction, 1)}] = GetText(instruction, 2); break;
         case Spirv::OP_DECORATE: decorations[{Get(instruction, 0), Get(instruction, 1)}] = Get(instruction, 2); break;
         case Spirv::OP_MEMBER_DECORATE:
            if (Get(instruction, 2) == Spirv::OFFSET)
            {
               offsets[{Get(instruction, 0), Get(instruction, 1)}] = Get(instruction, 3);
               break;
            }
            member_decorations.push_back(instruction);
            if (Get(instruction, 2) == Spirv::ROW_MAJOR)
               row_major.emplace(Get(instruction, 0), Get(instruction, 1));
            break;
         case Spirv::OP_VARIABLE:
            if (const Instruction* pointer = Find(Get(instruction, 0)))
               variables.push_back({.id = Get(instruction, 1), .storage = Get(instruction, 2), .type = Get(*pointer, 2)});
            break;
         case Spirv::OP_CONSTANT: declared.emplace(Get(instruction, 1), instruction); break;
         default:
            if (instruction.op >= Spirv::OP_TYPE_BOOL && instruction.op <= Spirv::OP_TYPE_POINTER)
               declared.emplace(Get(instruction, 0), instruction);
         }
      }
   }

   const Instruction* Find(uint32_t id) const
   {
      const auto it = declared.find(id);
      return it != declared.end() ? &it->second : nullptr;
   }

   bool Is(uint32_t id, uint32_t op) const
   {
      const Instruction* found = Find(id);
      return found && found->op == op;
   }

   std::string_view GetName(uint32_t id) const
   {
      const auto it = names.find(id);
      return it != names.end() ? it->second : std::string_view();
   }

   std::string_view GetMemberName(uint32_t type, uint32_t member) const
   {
      const auto it = member_names.find({type, member});
      return it != member_names.end() ? it->second : std::string_view();
   }

   std::optional<uint32_t> GetDecoration(uint32_t id, uint32_t decoration) const
   {
      const auto it = decorations.find({id, decoration});
      return it != decorations.end() ? std::optional(it->second) : std::nullopt;
   }

   // The set and the binding
   std::pair<uint32_t, uint32_t> GetBinding(uint32_t id) const
   {
      return {GetDecoration(id, Spirv::DESCRIPTOR_SET).value_or(0), GetDecoration(id, Spirv::BINDING).value_or(0)};
   }

   uint32_t GetOffset(uint32_t type, uint32_t member) const
   {
      const auto it = offsets.find({type, member});
      return it != offsets.end() ? it->second : 0;
   }

   uint32_t GetConstant(uint32_t id) const
   {
      const Instruction* constant = Find(id);
      return constant && constant->op == Spirv::OP_CONSTANT ? Get(*constant, 2) : 0;
   }

   uint32_t GetComponents(uint32_t type) const
   {
      const Instruction* found = Find(type);
      return found && found->op == Spirv::OP_TYPE_VECTOR ? Get(*found, 2) : 1;
   }

   bool IsFloat4(uint32_t type) const
   {
      const Instruction* found = Find(type);
      return found && found->op == Spirv::OP_TYPE_VECTOR && Get(*found, 2) == 4 && Is(Get(*found, 1), Spirv::OP_TYPE_FLOAT);
   }

   // How many registers of floats: 0 for something else
   uint32_t CountFloat4(uint32_t type) const
   {
      const Instruction* found = Find(type);
      if (found && found->op == Spirv::OP_TYPE_ARRAY && IsFloat4(Get(*found, 1)))
         return GetConstant(Get(*found, 2));
      return IsFloat4(type) ? 1 : 0;
   }

   // The register and the kind of what's bound through a variable. Nothing for the inputs, the push constants...
   std::optional<std::pair<char, Kind>> GetKind(const Variable& variable) const
   {
      const Instruction* type = Find(variable.type);
      if (!type)
         return std::nullopt;
      if (type->op == Spirv::OP_TYPE_STRUCT)
      {
         if (variable.storage == UNIFORM && !GetDecoration(variable.type, Spirv::BUFFER_BLOCK))
            return std::pair('b', Kind::UniformBuffer);
         return variable.storage == UNIFORM || variable.storage == STORAGE_BUFFER ? std::optional(std::pair('t', Kind::StorageBuffer)) : std::nullopt;
      }
      if (variable.storage != UNIFORM_CONSTANT)
         return std::nullopt;
      switch (type->op)
      {
      case Spirv::OP_TYPE_SAMPLER: return std::pair('s', Kind::Sampler);
      case Spirv::OP_TYPE_SAMPLED_IMAGE: return std::pair('t', Kind::CombinedImage);
      case Spirv::OP_TYPE_IMAGE:
      {
         const bool storage = Get(*type, 6) == 2;
         if (Get(*type, 2) == DIMENSION_BUFFER)
            return std::pair(storage ? 'u' : 't', storage ? Kind::StorageTexelBuffer : Kind::TexelBuffer);
         return std::pair(storage ? 'u' : 't', storage ? Kind::StorageImage : Kind::Image);
      }
      default: return std::nullopt;
      }
   }

   uint32_t GetDimension(uint32_t type) const
   {
      const Instruction* found = Find(type);
      if (found && found->op == Spirv::OP_TYPE_SAMPLED_IMAGE)
         found = Find(Get(*found, 1));
      return found && found->op == Spirv::OP_TYPE_IMAGE ? Get(*found, 2) : 0;
   }
};

std::string_view Describe(Kind kind)
{
   switch (kind)
   {
   case Kind::Image: return "a texture";
   case Kind::CombinedImage: return "a texture with its sampler";
   case Kind::StorageImage: return "a RW texture";
   case Kind::TexelBuffer: return "a typed buffer";
   case Kind::StorageTexelBuffer: return "a RW typed buffer";
   case Kind::StorageBuffer: return "a structured or raw buffer";
   case Kind::UniformBuffer: return "a cbuffer";
   case Kind::Sampler: return "a sampler";
   }
   return "";
}

// "TEXCOORD" and "texcoord0" are the same
std::string NormalizeSemantic(std::string_view name)
{
   std::string text(name);
   std::ranges::transform(text, text.begin(), [](char c) { return char(std::tolower(uint8_t(c))); });
   if (!text.empty() && !std::isdigit(uint8_t(text.back())))
      text += '0';
   // D3D9's second color
   return text == "specular0" ? "color1" : text;
}

// The two samplers whose indices are in a dword: "s0_s1_idx" up to 2.x, "s0_sPad" or, with the names of the game's, "s0_Scene_s1_Bloom" from 3.0 on
std::array<std::optional<uint32_t>, 2> ParseSamplers(std::string_view name, const Module& module)
{
   const auto low = ParseRegister(name, "s");
   if (!low)
      return {};
   std::vector<std::pair<uint32_t, std::string_view>> high;
   for (size_t at = name.find("_s", 1); at != std::string_view::npos; at = name.find("_s", at + 1))
   {
      if (const auto found = ParseRegister(name.substr(at + 1), "s"))
         high.emplace_back(found->first, name.substr(at + 1));
   }
   // A name of the game's can look like another sampler's: the texture's variable has the right one
   if (high.size() > 1)
   {
      std::erase_if(high, [&](const auto& sampler) {
         return std::ranges::none_of(module.names, [&](const auto& named) { return named.second.size() > sampler.second.size() && named.second.starts_with(sampler.second) && named.second[sampler.second.size()] == '_'; });
      });
   }
   return {low->first, high.size() == 1 ? std::optional(high.front().first) : std::nullopt};
}

void ReadPushConstants(const Module& module, uint32_t type, Layout& layout)
{
   const Instruction* members = module.Find(type);
   for (uint32_t i = 0; members && i + 1 < members->operands.size(); i++)
   {
      const std::string_view name = module.GetMemberName(type, i);
      const uint32_t offset = module.GetOffset(type, i);
      const Instruction* member = module.Find(members->operands[i + 1]);
      if (!member || member->op != Spirv::OP_TYPE_INT)
         continue;
      const uint32_t bits = Get(*member, 1);
      if (bits == 16)
      {
         if (const auto sampler = ParseRegister(name, "s"))
            layout.sampler_indices.push_back({.slot = sampler->first, .offset = offset & ~3u, .shift = (offset & 3) * 8});
      }
      else if (bits == 32)
      {
         const auto samplers = ParseSamplers(name, module);
         for (uint32_t half = 0; half < samplers.size(); half++)
         {
            if (samplers[half])
               layout.sampler_indices.push_back({.slot = *samplers[half], .offset = offset, .shift = half * 16});
         }
      }
      else if (bits == 64)
      {
         const Layout::Place place = {.in_memory = true, .address_offset = offset};
         if (const auto constant = ParseRegister(name, "c"))
            layout.constants.push_back({.first = constant->first, .count = 1, .place = place});
         else if (name == "c")
            layout.unnamed_constants = {.place = place};
      }
   }
   if (!layout.unnamed_constants || !layout.unnamed_constants->place.in_memory)
      return;
   // The struct the address is of: the floats are first
   for (const auto& [id, pointer] : module.declared)
   {
      if (pointer.op != Spirv::OP_TYPE_POINTER || Get(pointer, 1) != PHYSICAL_STORAGE_BUFFER || !module.Is(Get(pointer, 2), Spirv::OP_TYPE_STRUCT) || !module.GetDecoration(Get(pointer, 2), BLOCK))
         continue;
      const std::span<const uint32_t> types = module.Find(Get(pointer, 2))->operands.subspan(1);
      layout.unnamed_constants->count = uint32_t(std::ranges::find_if_not(types, [&](uint32_t member) { return module.IsFloat4(member); }) - types.begin());
   }
}

// The float constants of D3D9
void ReadConstants(const Module& module, const Module::Variable& variable, Layout& layout)
{
   const std::string_view name = module.GetName(variable.id);
   const auto [set, binding] = module.GetBinding(variable.id);
   const Layout::Place place = {.set = set, .binding = binding};
   const std::span<const uint32_t> types = module.Find(variable.type)->operands.subspan(1);
   if (const auto constant = ParseRegister(name, "c"))
   {
      if (!types.empty())
         layout.constants.push_back({.first = constant->first, .count = module.CountFloat4(types[0]), .place = place, .offset = module.GetOffset(variable.type, 0)});
      return;
   }
   if (name != "c" && name != "cF")
      return;
   bool named = false;
   for (uint32_t i = 0; i < types.size(); i++)
   {
      const std::string_view member = module.GetMemberName(variable.type, i);
      const auto constant = member == "f" || (member == "m" && name == "cF") ? std::optional(std::pair(0u, std::string_view())) : ParseRegister(member, "c");
      if (!constant)
         continue;
      named = true;
      layout.constants.push_back({.first = constant->first, .count = module.CountFloat4(types[i]), .place = place, .offset = module.GetOffset(variable.type, i)});
   }
   if (!named && !types.empty())
      layout.unnamed_constants = {.count = module.CountFloat4(types[0]), .place = place, .offset = module.GetOffset(variable.type, 0)};
}
} // namespace

Layout Read(std::span<const uint32_t> words)
{
   const Module module(words);
   Layout layout;
   for (const Module::Variable& variable : module.variables)
   {
      const std::string_view name = module.GetName(variable.id);
      const auto [set, binding] = module.GetBinding(variable.id);
      if (variable.storage == PUSH_CONSTANT)
         ReadPushConstants(module, variable.type, layout);
      else if (variable.storage == INPUT || variable.storage == OUTPUT)
      {
         const std::optional<uint32_t> location = module.GetDecoration(variable.id, Spirv::LOCATION);
         if (!location || name.empty())
            continue;
         const bool output = variable.storage == OUTPUT;
         std::string_view semantic = name;
         if (const std::string_view prefix = output ? "out_" : "in_"; name.starts_with(prefix)) // D3D9's up to 2.x
            semantic.remove_prefix(prefix.size());
         else if (const auto numbered = ParseRegister(name, output ? "o" : "v")) // From 3.0 on: "v0_texcoord0"
            semantic = numbered->second.substr(std::min<size_t>(numbered->second.size(), 1));
         if (semantic.empty())
            layout.has_semantics = false;
         else
            layout.semantics.push_back({.name = NormalizeSemantic(semantic), .output = output, .location = *location, .component = module.GetDecoration(variable.id, Spirv::COMPONENT).value_or(0)});
      }
      else if (name == "sampler_heap")
         layout.sampler_heap = {.set = set, .binding = binding};
      else if (const auto kind = module.GetKind(variable))
      {
         const auto [type, what] = *kind;
         if (type == 'b')
         {
            if (const auto slot = ParseRegister(name, "cb"))
               layout.resources.push_back({.type = 'b', .slot = slot->first, .kind = what, .set = set, .binding = binding});
            else
               ReadConstants(module, variable, layout);
            continue;
         }
         // D3D9's textures have the names of their samplers, but for some versions
         auto slot = ParseRegister(name, what == Kind::StorageBuffer && name.starts_with('u') ? "u" : std::string_view(&type, 1));
         if (!slot && type == 't')
            slot = ParseRegister(name, "s");
         if (slot)
            layout.resources.push_back({.type = what == Kind::StorageBuffer ? name.front() : type, .slot = slot->first, .kind = what, .dimension = module.GetDimension(variable.type), .set = set, .binding = binding});
      }
   }
   return layout;
}

namespace {
class Rewriter
{
public:
   Rewriter(std::span<const uint32_t> words, const Layout& layout) : words(words), layout(layout), module(words), bound(words[Spirv::BOUND_WORD]) {}

   std::expected<Words, std::string> Run()
   {
      FindUses();
      for (const Module::Variable& variable : module.variables)
      {
         if (std::string error = Move(variable); !error.empty())
            return Error(std::move(error));
      }
      Declare();
      return Write();
   }

private:
   // A cbuffer of the replacement's with D3D9's constants: each member it reads, in one of the buffers DXVK has them in
   struct Constants
   {
      struct Member
      {
         size_t buffer = 0;
         uint32_t index = 0;
      };

      uint32_t type = 0;
      std::map<uint32_t, Member> members;
   };

   struct Buffer
   {
      Layout::Place place;
      std::vector<std::pair<uint32_t, uint32_t>> members; // The replacement's struct's, and their offsets
      uint32_t source = 0; // That struct
      uint32_t type = 0, pointer = 0, variable = 0;
   };

   uint32_t NewId() { return bound++; }

   static std::span<const uint32_t> GetArguments(const Instruction& call) { return call.operands.subspan(std::min<size_t>(call.operands.size(), 3)); }

   // Which members of the cbuffers are read, and which variables otherwise than through a member
   void FindUses()
   {
      bool in_function = false;
      for (size_t at = Spirv::HEADER_WORDS; at < words.size();)
      {
         const std::optional<Instruction> instruction = Spirv::ReadInstruction(words, at);
         if (!instruction)
            return;
         at = instruction->GetEnd();
         in_function |= instruction->op == Spirv::OP_FUNCTION;
         if (!in_function)
            continue;
         if (instruction->op == Spirv::OP_ACCESS_CHAIN || instruction->op == IN_BOUNDS_ACCESS_CHAIN)
         {
            if (module.Is(Get(*instruction, 3), Spirv::OP_CONSTANT))
               read_members[Get(*instruction, 2)].insert(module.GetConstant(Get(*instruction, 3)));
            else
               loaded.insert(Get(*instruction, 2));
         }
         else if (instruction->op == FUNCTION_CALL)
            passed.insert_range(GetArguments(*instruction));
         else if (instruction->op == Spirv::OP_LOAD)
            loaded.insert(Get(*instruction, 2));
      }
   }

   std::string Move(const Module::Variable& variable)
   {
      if (variable.storage == INPUT || variable.storage == OUTPUT)
         return MoveSemantic(variable);
      if (variable.storage == PUSH_CONSTANT)
         return "it has push constants of its own";
      if (variable.storage != UNIFORM_CONSTANT && variable.storage != UNIFORM && variable.storage != STORAGE_BUFFER)
         return {};
      const std::string_view name = module.GetName(variable.id);
      const auto [set, slot] = module.GetBinding(variable.id);
      if (set == Resources::Bindings::VULKAN_SET)
         return {};
      const auto kind = module.GetKind(variable);
      if (!kind)
         return std::format("\"{}\" isn't a single resource: DXVK binds each register by itself, declare them so", name);
      if (set != 0)
         return std::format("\"{}\" is in space {}: the game's registers are in none, without [[vk::binding]]", name, set);
      auto [type, what] = *kind;
      if (name.starts_with("counter.var."))
         return std::format("\"{}\", the counter of a buffer, can't be bound", name);
      // Whose HLSL type says if it's written: DXC decorates the members of the ones that only are read
      if (what == Kind::StorageBuffer && !IsReadOnly(variable.type))
         type = 'u';
      if (what == Kind::Sampler)
      {
         const auto index = std::ranges::find(layout.sampler_indices, slot, &Layout::SamplerIndex::slot);
         if (layout.sampler_heap && index != layout.sampler_indices.end())
         {
            if (passed.contains(variable.id))
               return std::format("the sampler \"{}\" is passed to a function", name);
            samplers.emplace(variable.id, *index);
            removed.insert(variable.id);
            return {};
         }
      }
      const Layout::Resource* found = nullptr;
      const uint32_t dimension = module.GetDimension(variable.type);
      for (const Layout::Resource& resource : layout.resources)
      {
         const bool is_combined_sampler = what == Kind::Sampler && resource.kind == Kind::CombinedImage;
         if ((resource.type != type && !is_combined_sampler) || resource.slot != slot)
            continue;
         // D3D9's have one of each dimension
         if (!found || (resource.dimension == dimension && found->dimension != dimension))
            found = &resource;
      }
      if (found)
      {
         const bool is_combined = found->kind == Kind::CombinedImage && (what == Kind::Image || what == Kind::Sampler);
         if (found->kind != what && !is_combined)
            return std::format("\"{}\" in {}{} is {}, and DXVK binds {} there", name, type, slot, Describe(what), Describe(found->kind));
         moved.emplace(variable.id, std::pair(found->set, found->binding));
         return {};
      }
      if (type == 'b' && slot == 0 && (!layout.constants.empty() || layout.unnamed_constants))
         return MoveConstants(variable);
      return std::format("\"{}\" is in {}{}, which the game's shader doesn't read", name, type, slot);
   }

   bool IsReadOnly(uint32_t type) const
   {
      return std::ranges::any_of(module.member_decorations, [&](const Instruction& decoration) { return Get(decoration, 0) == type && Get(decoration, 2) == Spirv::NON_WRITABLE; });
   }

   std::string MoveSemantic(const Module::Variable& variable)
   {
      const bool output = variable.storage == OUTPUT;
      std::string_view name = module.GetName(variable.id);
      const std::string_view prefix = output ? "out.var." : "in.var.";
      if (!module.GetDecoration(variable.id, Spirv::LOCATION) || !name.starts_with(prefix) || !layout.has_semantics)
         return {};
      name.remove_prefix(prefix.size());
      const std::string semantic = NormalizeSemantic(name);
      // The targets of a pixel shader have their numbers in both
      if (semantic.starts_with("sv_"))
         return {};
      const auto found = std::ranges::find_if(layout.semantics, [&](const Layout::Semantic& other) { return other.output == output && other.name == semantic; });
      if (found == layout.semantics.end())
         return std::format("{} {}, which the game's shader doesn't have", output ? "it writes" : "it reads", name);
      if (found->component + module.GetComponents(variable.type) > 4)
         return std::format("{} has more components than the game's", name);
      locations.emplace(variable.id, std::pair(found->location, found->component));
      return {};
   }

   uint32_t GetSize(uint32_t struct_type, uint32_t member) const
   {
      const uint32_t id = Get(*module.Find(struct_type), member + 1);
      const Instruction* type = module.Find(id);
      if (type && type->op == Spirv::OP_TYPE_ARRAY)
         return module.GetConstant(Get(*type, 2)) * module.GetDecoration(id, Spirv::ARRAY_STRIDE).value_or(REGISTER_SIZE);
      if (type && type->op == Spirv::OP_TYPE_MATRIX)
         return (module.row_major.contains({struct_type, member}) ? module.GetComponents(Get(*type, 1)) : Get(*type, 2)) * REGISTER_SIZE;
      uint32_t size = 0;
      if (type && type->op == Spirv::OP_TYPE_STRUCT)
      {
         for (uint32_t i = 0; i + 1 < type->operands.size(); i++)
            size = std::max(size, module.GetOffset(id, i) + GetSize(id, i));
         return size;
      }
      return module.GetComponents(id) * 4;
   }

   std::string MoveConstants(const Module::Variable& variable)
   {
      const std::string_view name = module.GetName(variable.id);
      if (passed.contains(variable.id) || loaded.contains(variable.id))
         return std::format("the cbuffer \"{}\" is read as a whole", name);
      const uint32_t count = uint32_t(module.Find(variable.type)->operands.size() - 1);
      const auto get_registers = [&](uint32_t member) {
         const uint32_t offset = module.GetOffset(variable.type, member);
         return std::pair(offset / REGISTER_SIZE, (offset + std::max(GetSize(variable.type, member), 1u) - 1) / REGISTER_SIZE);
      };
      std::vector<Layout::Constants> found = layout.constants;
      if (found.empty())
      {
         std::set<uint32_t> declared;
         for (uint32_t member = 0; member < count; member++)
         {
            const auto [first, last] = get_registers(member);
            for (uint32_t i = first; i <= last; i++)
               declared.insert(i);
         }
         if (declared.size() != layout.unnamed_constants->count)
            return std::format("DXVK only says that the game's shader reads {} constants: the cbuffer \"{}\" has to declare all of them, and no others, and declares {}", layout.unnamed_constants->count, name, declared.size());
         for (uint32_t offset = layout.unnamed_constants->offset; const uint32_t i : declared)
         {
            found.push_back({.first = i, .count = 1, .place = layout.unnamed_constants->place, .offset = offset});
            offset += REGISTER_SIZE;
         }
      }
      const auto get_offset = [](const Layout::Constants& range, uint32_t constant) { return range.offset + (constant - range.first) * REGISTER_SIZE; };
      Constants moved_constants = {.type = variable.type};
      const size_t first_buffer = buffers.size();
      for (const uint32_t member : read_members[variable.id])
      {
         if (member >= count)
            return "it reads a member that isn't there";
         const auto [first, last] = get_registers(member);
         const auto find = [&](uint32_t constant) { return std::ranges::find_if(found, [&](const Layout::Constants& range) { return constant >= range.first && constant - range.first < range.count; }); };
         const auto start = find(first);
         for (uint32_t i = first; i <= last; i++)
         {
            const auto range = find(i);
            if (range == found.end())
               return std::format("\"{}\" is in c{}, which the game's shader doesn't read", module.GetMemberName(variable.type, member), i);
            if (range->place != start->place || get_offset(*range, i) != get_offset(*start, i))
               return std::format("\"{}\" is in c{} to c{}, which DXVK has apart: declare each one by itself", module.GetMemberName(variable.type, member), first, last);
         }
         const auto known = std::find_if(buffers.begin() + ptrdiff_t(first_buffer), buffers.end(), [&](const Buffer& buffer) { return buffer.place == start->place; });
         const size_t index = size_t(known - buffers.begin());
         if (known == buffers.end())
            buffers.push_back({.place = start->place, .source = variable.type});
         buffers[index].members.emplace_back(member, get_offset(*start, first) + module.GetOffset(variable.type, member) % REGISTER_SIZE);
         moved_constants.members[member] = {.buffer = index};
      }
      // Members are in the order of their offsets
      for (size_t i = first_buffer; i < buffers.size(); i++)
      {
         std::ranges::sort(buffers[i].members, {}, &std::pair<uint32_t, uint32_t>::second);
         for (uint32_t index = 0; index < buffers[i].members.size(); index++)
            moved_constants.members[buffers[i].members[index].first].index = index;
      }
      constants.emplace(variable.id, std::move(moved_constants));
      removed.insert(variable.id);
      return {};
   }

   // An existing one or a new: only structs and arrays can be declared twice
   uint32_t GetType(uint32_t op, std::initializer_list<uint32_t> operands)
   {
      for (const auto& [id, type] : module.declared)
      {
         if (type.op == op && std::ranges::equal(type.operands.subspan(1), operands))
            return id;
      }
      const std::pair<uint32_t, Words> key = {op, Words(operands)};
      const auto [it, added] = types.try_emplace(key, 0);
      if (added)
      {
         it->second = NewId();
         Append(declarations, op, {it->second}, key.second);
      }
      return it->second;
   }

   uint32_t GetConstant(uint32_t value)
   {
      const auto [it, added] = values.try_emplace(value, 0);
      if (added)
      {
         const uint32_t type = GetType(Spirv::OP_TYPE_INT, {32, 0});
         it->second = NewId();
         Append(declarations, Spirv::OP_CONSTANT, {type, it->second, value});
      }
      return it->second;
   }

   uint32_t DeclareVariable(uint32_t type, uint32_t storage)
   {
      const uint32_t pointer = GetType(Spirv::OP_TYPE_POINTER, {storage, type}), id = NewId();
      Append(declarations, Spirv::OP_VARIABLE, {pointer, id, storage});
      variables.push_back(id);
      return id;
   }

   void DecorateBinding(uint32_t id, uint32_t set, uint32_t binding)
   {
      Append(decorations, Spirv::OP_DECORATE, {id, Spirv::DESCRIPTOR_SET, set});
      Append(decorations, Spirv::OP_DECORATE, {id, Spirv::BINDING, binding});
   }

   void Declare()
   {
      if (samplers.empty() && buffers.empty())
         return;
      uint_type = GetType(Spirv::OP_TYPE_INT, {32, 0});
      std::map<uint32_t, uint32_t> pushed; // The members by their offsets
      for (const auto& [id, index] : samplers)
         pushed[index.offset] = uint_type;
      for (const Buffer& buffer : buffers)
      {
         if (buffer.place.in_memory)
            pushed[buffer.place.address_offset] = address_type = GetType(Spirv::OP_TYPE_VECTOR, {uint_type, 2});
      }
      if (!pushed.empty())
      {
         const uint32_t type = NewId();
         Words members;
         for (const auto& [offset, member] : pushed)
         {
            Append(decorations, Spirv::OP_MEMBER_DECORATE, {type, uint32_t(members.size()), Spirv::OFFSET, offset});
            push_members[offset] = GetConstant(uint32_t(members.size()));
            members.push_back(member);
         }
         Append(decorations, Spirv::OP_DECORATE, {type, BLOCK});
         Append(declarations, Spirv::OP_TYPE_STRUCT, {type}, members);
         push_constants = DeclareVariable(type, PUSH_CONSTANT);
      }
      if (!samplers.empty())
      {
         const uint32_t type = NewId();
         sampler_type = GetType(Spirv::OP_TYPE_SAMPLER, {});
         Append(declarations, Spirv::OP_TYPE_RUNTIME_ARRAY, {type, sampler_type});
         sampler_heap = DeclareVariable(type, UNIFORM_CONSTANT);
         DecorateBinding(sampler_heap, layout.sampler_heap->set, layout.sampler_heap->binding);
         sampler_pointer = GetType(Spirv::OP_TYPE_POINTER, {UNIFORM_CONSTANT, sampler_type});
         capabilities.push_back(RUNTIME_DESCRIPTOR_ARRAY);
         extensions.push_back("SPV_EXT_descriptor_indexing");
      }
      if (address_type != 0)
      {
         capabilities.push_back(PHYSICAL_STORAGE_BUFFER_ADDRESSES);
         extensions.push_back("SPV_KHR_physical_storage_buffer");
      }
      for (Buffer& buffer : buffers)
      {
         buffer.type = NewId();
         Words members;
         for (const auto& [member, offset] : buffer.members)
         {
            Append(decorations, Spirv::OP_MEMBER_DECORATE, {buffer.type, uint32_t(members.size()), Spirv::OFFSET, offset});
            CopyMemberDecorations(buffer.source, member, buffer.type, uint32_t(members.size()));
            GetConstant(uint32_t(members.size()));
            members.push_back(module.Find(buffer.source)->operands[member + 1]);
         }
         Append(decorations, Spirv::OP_DECORATE, {buffer.type, BLOCK});
         Append(declarations, Spirv::OP_TYPE_STRUCT, {buffer.type}, members);
         if (buffer.place.in_memory)
         {
            buffer.pointer = GetType(Spirv::OP_TYPE_POINTER, {PHYSICAL_STORAGE_BUFFER, buffer.type});
            continue;
         }
         buffer.variable = DeclareVariable(buffer.type, UNIFORM);
         DecorateBinding(buffer.variable, buffer.place.set, buffer.place.binding);
      }
   }

   // The matrices'
   void CopyMemberDecorations(uint32_t type, uint32_t member, uint32_t new_type, uint32_t new_member)
   {
      for (const Instruction& decoration : module.member_decorations)
      {
         if (Get(decoration, 0) == type && Get(decoration, 1) == member)
            Append(decorations, Spirv::OP_MEMBER_DECORATE, {new_type, new_member}, decoration.operands.subspan(2));
      }
   }

   // A member of the push constants, in the function that's being written
   uint32_t LoadPushed(Words& out, uint32_t offset, uint32_t type)
   {
      const uint32_t pointer = NewId(), value = NewId();
      Append(out, Spirv::OP_ACCESS_CHAIN, {GetType(Spirv::OP_TYPE_POINTER, {PUSH_CONSTANT, type}), pointer, push_constants, push_members.at(offset)});
      Append(out, Spirv::OP_LOAD, {type, value, pointer});
      return value;
   }

   uint32_t GetMemoryPointer(uint32_t pointer) { return GetType(Spirv::OP_TYPE_POINTER, {PHYSICAL_STORAGE_BUFFER, Get(*module.Find(pointer), 2)}); }

   // False for an instruction that stays as it is
   bool WriteChanged(Words& out, const Instruction& instruction)
   {
      const uint32_t base = Get(instruction, 2);
      if (instruction.op == Spirv::OP_LOAD)
      {
         if (const auto sampler = samplers.find(base); sampler != samplers.end())
         {
            const uint32_t index = NewId(), pointer = NewId();
            const uint32_t pushed = LoadPushed(out, sampler->second.offset, uint_type);
            Append(out, BIT_FIELD_U_EXTRACT, {uint_type, index, pushed, GetConstant(sampler->second.shift), GetConstant(16)});
            Append(out, Spirv::OP_ACCESS_CHAIN, {sampler_pointer, pointer, sampler_heap, index});
            Append(out, Spirv::OP_LOAD, {instruction.operands[0], instruction.operands[1], pointer});
            return true;
         }
         if (memory_pointers.contains(base))
         {
            Append(out, Spirv::OP_LOAD, {instruction.operands[0], instruction.operands[1], base, ALIGNED, 4});
            return true;
         }
         return false;
      }
      if (instruction.op != Spirv::OP_ACCESS_CHAIN && instruction.op != IN_BOUNDS_ACCESS_CHAIN)
         return false;
      if (memory_pointers.contains(base))
      {
         memory_pointers.insert(instruction.operands[1]);
         Append(out, instruction.op, {GetMemoryPointer(instruction.operands[0])}, instruction.operands.subspan(1));
         return true;
      }
      const auto moved_constants = constants.find(base);
      if (moved_constants == constants.end())
         return false;
      const Constants::Member& member = moved_constants->second.members.at(module.GetConstant(instruction.operands[3]));
      const Buffer& buffer = buffers[member.buffer];
      const uint32_t index = GetConstant(member.index);
      if (!buffer.place.in_memory)
      {
         Append(out, instruction.op, {instruction.operands[0], instruction.operands[1], buffer.variable, index}, instruction.operands.subspan(4));
         return true;
      }
      const uint32_t address = LoadPushed(out, buffer.place.address_offset, address_type), pointer = NewId();
      Append(out, BITCAST, {buffer.pointer, pointer, address});
      memory_pointers.insert(instruction.operands[1]);
      Append(out, instruction.op, {GetMemoryPointer(instruction.operands[0]), instruction.operands[1], pointer, index}, instruction.operands.subspan(4));
      return true;
   }

   // The names and decorations of what's gone or elsewhere now
   bool IsDropped(const Instruction& instruction) const
   {
      const uint32_t id = Get(instruction, 0), decoration = Get(instruction, 1);
      switch (instruction.op)
      {
      case Spirv::OP_NAME: return removed.contains(id);
      case Spirv::OP_VARIABLE: return removed.contains(decoration);
      case Spirv::OP_DECORATE:
         return removed.contains(id) || (moved.contains(id) && (decoration == Spirv::DESCRIPTOR_SET || decoration == Spirv::BINDING)) ||
            (locations.contains(id) && (decoration == Spirv::LOCATION || decoration == Spirv::COMPONENT));
      default: return false;
      }
   }

   std::expected<Words, std::string> Write()
   {
      for (const auto& [id, place] : moved)
         DecorateBinding(id, place.first, place.second);
      for (const auto& [id, place] : locations)
      {
         Append(decorations, Spirv::OP_DECORATE, {id, Spirv::LOCATION, place.first});
         if (place.second != 0)
            Append(decorations, Spirv::OP_DECORATE, {id, Spirv::COMPONENT, place.second});
      }
      // The functions first: what they need is declared ahead of them
      Words functions;
      size_t functions_begin = words.size();
      for (size_t at = Spirv::HEADER_WORDS; at < words.size();)
      {
         const std::optional<Instruction> instruction = Spirv::ReadInstruction(words, at);
         if (!instruction)
            return Error("its SPIR-V is cut short");
         at = instruction->GetEnd();
         if (instruction->op == Spirv::OP_FUNCTION)
            functions_begin = std::min(functions_begin, instruction->begin);
         if (instruction->begin < functions_begin)
            continue;
         if (instruction->op == FUNCTION_CALL && std::ranges::any_of(GetArguments(*instruction), [&](uint32_t argument) { return memory_pointers.contains(argument); }))
            return Error("it passes a constant to a function by reference");
         if (!WriteChanged(functions, *instruction))
            Append(functions, words, *instruction);
      }
      Words result(words.begin(), words.begin() + Spirv::HEADER_WORDS);
      bool has_extensions = false, has_decorations = false;
      for (size_t at = Spirv::HEADER_WORDS; at < functions_begin;)
      {
         const std::optional<Instruction> instruction = Spirv::ReadInstruction(words, at);
         at = instruction->GetEnd();
         const uint32_t op = instruction->op;
         if (!has_extensions && op != Spirv::OP_CAPABILITY)
         {
            has_extensions = true;
            for (const uint32_t capability : capabilities)
               Append(result, Spirv::OP_CAPABILITY, {capability});
            for (const std::string_view extension : extensions)
               Append(result, EXTENSION, {}, Spirv::MakeString(extension));
         }
         // Ahead of the first type
         if (!has_decorations && op >= 19 && op <= Spirv::OP_VARIABLE)
         {
            has_decorations = true;
            result.insert(result.end(), decorations.begin(), decorations.end());
         }
         if (op == Spirv::OP_MEMORY_MODEL && std::ranges::contains(capabilities, uint32_t(PHYSICAL_STORAGE_BUFFER_ADDRESSES)))
            Append(result, op, {PHYSICAL_STORAGE_BUFFER_64, Get(*instruction, 1)});
         else if (op == Spirv::OP_ENTRY_POINT)
            WriteEntryPoint(result, *instruction);
         else if (!IsDropped(*instruction))
            Append(result, words, *instruction);
      }
      result.insert(result.end(), declarations.begin(), declarations.end());
      result.insert(result.end(), functions.begin(), functions.end());
      result[Spirv::BOUND_WORD] = bound;
      return result;
   }

   // From SPIR-V 1.4 on it names all of the variables
   void WriteEntryPoint(Words& out, const Instruction& instruction) const
   {
      constexpr uint32_t VERSION_1_4 = 0x10400;
      const auto listed = instruction.operands.begin() + ptrdiff_t(std::min(2 + GetText(instruction, 2).size() / 4 + 1, instruction.operands.size()));
      Words operands(instruction.operands.begin(), listed);
      std::copy_if(listed, instruction.operands.end(), std::back_inserter(operands), [&](uint32_t id) { return !removed.contains(id); });
      if (words[1] >= VERSION_1_4)
         operands.append_range(variables);
      Append(out, instruction.op, {}, operands);
   }

   std::span<const uint32_t> words;
   const Layout& layout;
   const Module module;
   uint32_t bound = 0;

   std::map<uint32_t, std::set<uint32_t>> read_members; // By variable
   std::unordered_set<uint32_t> loaded, passed;

   // By variable of the replacement's
   std::map<uint32_t, std::pair<uint32_t, uint32_t>> moved; // The set and the binding
   std::map<uint32_t, std::pair<uint32_t, uint32_t>> locations; // And the component
   std::map<uint32_t, Layout::SamplerIndex> samplers;
   std::map<uint32_t, Constants> constants;
   std::unordered_set<uint32_t> removed;
   std::vector<Buffer> buffers;

   std::vector<uint32_t> capabilities;
   std::vector<std::string_view> extensions;
   Words decorations, declarations;
   std::map<std::pair<uint32_t, Words>, uint32_t> types;
   std::map<uint32_t, uint32_t> values; // Constants
   std::vector<uint32_t> variables; // The new ones
   std::map<uint32_t, uint32_t> push_members; // The constants of their indices, by offset
   uint32_t uint_type = 0, address_type = 0, sampler_type = 0, sampler_pointer = 0, sampler_heap = 0, push_constants = 0;
   std::unordered_set<uint32_t> memory_pointers; // Of the replacement's, now to a buffer in memory
};

std::atomic<bool> any = false;
std::shared_mutex shaders_mutex;
std::unordered_map<uint32_t, std::unique_ptr<const Shader>> shaders;
} // namespace

std::expected<std::vector<uint32_t>, std::string> Apply(std::span<const uint32_t> words, const Layout& layout)
{
   return Rewriter(words, layout).Run();
}

void Track(uint32_t hash, std::span<const uint8_t> bytecode)
{
   if (Find(hash))
      return;
   const std::string_view key = DxvkKey::Find(bytecode);
   if (key.empty())
      return;
   auto shader = std::make_unique<const Shader>(Shader{.key = std::string(key), .key_hash = DxvkKey::GetHash(key), .layout = Read(Spirv::GetWords(bytecode))});
   std::scoped_lock lock(shaders_mutex);
   shaders.try_emplace(hash, std::move(shader));
   any.store(true, std::memory_order_release);
}

const Shader* Find(uint32_t hash)
{
   if (!any.load(std::memory_order_acquire))
      return nullptr;
   std::shared_lock lock(shaders_mutex);
   const auto it = shaders.find(hash);
   return it != shaders.end() ? it->second.get() : nullptr;
}

uint32_t GetKeyHash(uint32_t hash)
{
   const Shader* shader = Find(hash);
   return shader ? shader->key_hash : 0;
}
} // namespace Luma::Shaders::DxvkBindings
