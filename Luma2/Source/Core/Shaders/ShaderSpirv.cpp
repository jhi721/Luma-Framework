#include "Shaders/ShaderSpirv.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <expected>
#include <filesystem>
#include <format>
#include <map>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <Windows.h>

#include "Shaders/ShaderSpirvInstructions.hpp"

namespace Luma {
namespace Shaders {
namespace Spirv {
namespace {
// A struct can't contain itself, but a broken module can say it does
constexpr uint32_t MAX_DEPTH = 16;

// Of spirv-tools/libspirv.h
struct Text
{
   const char* data;
   size_t size;
};

struct Tools
{
   void*(__cdecl* create_context)(uint32_t environment) = nullptr;
   void(__cdecl* destroy_context)(void* context) = nullptr;
   int32_t(__cdecl* to_text)(const void* context, const uint32_t* words, size_t word_count, uint32_t options, Text** text, void** diagnostic) = nullptr;
   void(__cdecl* destroy_text)(Text* text) = nullptr;
};

const Tools& GetTools()
{
   static const Tools tools = [] {
      Tools loaded;
      const std::filesystem::path path = FindSdkFile(L"SPIRV-Tools-shared.dll");
      const HMODULE module = path.empty() ? nullptr : LoadLibraryW(path.c_str());
      if (!module)
         return loaded;
      loaded.create_context = reinterpret_cast<decltype(loaded.create_context)>(GetProcAddress(module, "spvContextCreate"));
      loaded.destroy_context = reinterpret_cast<decltype(loaded.destroy_context)>(GetProcAddress(module, "spvContextDestroy"));
      loaded.to_text = reinterpret_cast<decltype(loaded.to_text)>(GetProcAddress(module, "spvBinaryToText"));
      loaded.destroy_text = reinterpret_cast<decltype(loaded.destroy_text)>(GetProcAddress(module, "spvTextDestroy"));
      return loaded;
   }();
   return tools;
}

enum StorageClass : uint32_t
{
   UNIFORM_CONSTANT = 0,
   INPUT = 1,
   UNIFORM = 2,
   OUTPUT = 3,
   PUSH_CONSTANT = 9,
   STORAGE_BUFFER = 12,
};

using Decorations = std::map<uint32_t, uint32_t>; // To the first operand, 0 without one

struct Type
{
   uint32_t op = 0;
   std::vector<uint32_t> operands; // After the result id
};

struct Variable
{
   uint32_t id = 0;
   uint32_t type = 0;
   uint32_t storage = 0;
};

struct EntryPoint
{
   uint32_t model = 0;
   std::string name;
   std::unordered_set<uint32_t> interface_ids; // Of all its inputs and outputs, and from SPIR-V 1.4 on of the rest it uses
};

struct Parsed
{
   std::unordered_map<uint32_t, std::string> names;
   std::map<std::pair<uint32_t, uint32_t>, std::string> member_names;
   std::unordered_map<uint32_t, Decorations> decorations;
   std::map<std::pair<uint32_t, uint32_t>, Decorations> member_decorations;
   std::unordered_map<uint32_t, Type> types;
   std::unordered_map<uint32_t, uint32_t> constants;
   std::vector<Variable> variables;
   std::vector<EntryPoint> entry_points;

   const Type* GetType(uint32_t id) const
   {
      const auto it = types.find(id);
      return it != types.end() ? &it->second : nullptr;
   }

   uint32_t GetConstant(uint32_t id) const
   {
      const auto it = constants.find(id);
      return it != constants.end() ? it->second : 0;
   }

   std::optional<uint32_t> GetDecoration(uint32_t id, uint32_t decoration) const
   {
      const auto it = decorations.find(id);
      return it != decorations.end() ? Get(it->second, decoration) : std::nullopt;
   }

   std::optional<uint32_t> GetMemberDecoration(uint32_t id, uint32_t member, uint32_t decoration) const
   {
      const auto it = member_decorations.find({id, member});
      return it != member_decorations.end() ? Get(it->second, decoration) : std::nullopt;
   }

   // Empty without one
   std::string GetName(uint32_t id) const
   {
      const auto it = names.find(id);
      return it != names.end() ? it->second : std::string();
   }

   static std::optional<uint32_t> Get(const Decorations& decorations, uint32_t decoration)
   {
      const auto it = decorations.find(decoration);
      return it != decorations.end() ? std::optional(it->second) : std::nullopt;
   }
};

// The declarations, which all come before the first function
std::optional<Parsed> Parse(std::span<const uint32_t> words)
{
   Parsed parsed;
   std::unordered_set<uint32_t> later; // Used ahead of their declarations
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         return std::nullopt;
      if (instruction->op == OP_FUNCTION)
         break;
      const std::span<const uint32_t> operands = instruction->operands;
      at = instruction->GetEnd();
      switch (instruction->op)
      {
      case OP_ENTRY_POINT:
         if (operands.size() >= 3)
         {
            EntryPoint entry = {.model = operands[0], .name = std::string(GetString(operands.subspan(2)))};
            const std::span<const uint32_t> ids = operands.subspan(std::min(2 + entry.name.size() / sizeof(uint32_t) + 1, operands.size()));
            entry.interface_ids.insert(ids.begin(), ids.end());
            parsed.entry_points.push_back(std::move(entry));
         }
         break;
      case OP_NAME:
         if (operands.size() >= 2)
            parsed.names[operands[0]] = GetString(operands.subspan(1));
         break;
      case OP_MEMBER_NAME:
         if (operands.size() >= 3)
            parsed.member_names[{operands[0], operands[1]}] = GetString(operands.subspan(2));
         break;
      case OP_DECORATE:
         if (operands.size() >= 2)
            parsed.decorations[operands[0]][operands[1]] = operands.size() > 2 ? operands[2] : 0;
         break;
      case OP_MEMBER_DECORATE:
         if (operands.size() >= 3)
            parsed.member_decorations[{operands[0], operands[1]}][operands[2]] = operands.size() > 3 ? operands[3] : 0;
         break;
      case OP_TYPE_BOOL:
      case OP_TYPE_INT:
      case OP_TYPE_FLOAT:
      case OP_TYPE_VECTOR:
      case OP_TYPE_MATRIX:
      case OP_TYPE_IMAGE:
      case OP_TYPE_SAMPLER:
      case OP_TYPE_SAMPLED_IMAGE:
      case OP_TYPE_ARRAY:
      case OP_TYPE_RUNTIME_ARRAY:
      case OP_TYPE_STRUCT:
      case OP_TYPE_POINTER:
         if (!operands.empty())
         {
            // Only a pointer can come after what's made of it: no type contains itself
            if (later.contains(operands[0]) && instruction->op != OP_TYPE_POINTER)
               return std::nullopt;
            const bool is_struct = instruction->op == OP_TYPE_STRUCT;
            const bool is_composite = is_struct || instruction->op == OP_TYPE_VECTOR || instruction->op == OP_TYPE_MATRIX || instruction->op == OP_TYPE_ARRAY || instruction->op == OP_TYPE_RUNTIME_ARRAY;
            for (const uint32_t part : operands.subspan(1, is_struct ? operands.size() - 1 : is_composite ? std::min<size_t>(operands.size() - 1, 1)
                                                                                                          : 0))
            {
               if (part == operands[0])
                  return std::nullopt;
               if (!parsed.types.contains(part))
                  later.insert(part);
            }
            if (!parsed.types.try_emplace(operands[0], instruction->op, std::vector(operands.begin() + 1, operands.end())).second)
               return std::nullopt;
         }
         break;
      case OP_CONSTANT:
      case OP_SPEC_CONSTANT:
         if (operands.size() >= 3)
            parsed.constants[operands[1]] = operands[2];
         break;
      case OP_VARIABLE:
         if (operands.size() >= 3)
            parsed.variables.push_back({operands[1], operands[0], operands[2]});
         break;
      default: break;
      }
   }
   return parsed;
}

// Whether the operands a type of its kind has are there: a broken module is skipped, not read past
bool IsComplete(const Type& type)
{
   switch (type.op)
   {
   case OP_TYPE_INT:
   case OP_TYPE_VECTOR:
   case OP_TYPE_MATRIX:
   case OP_TYPE_ARRAY:
   case OP_TYPE_POINTER: return type.operands.size() >= 2;
   case OP_TYPE_FLOAT:
   case OP_TYPE_RUNTIME_ARRAY:
   case OP_TYPE_SAMPLED_IMAGE: return !type.operands.empty();
   case OP_TYPE_IMAGE: return type.operands.size() >= 7;
   default: return true;
   }
}

struct Scalar
{
   Compiler::Variable::Kind kind = Compiler::Variable::Kind::Other;
   std::string_view name;
   uint32_t size = 0;
};

Scalar DescribeScalar(const Type& type)
{
   using Kind = Compiler::Variable::Kind;
   switch (type.op)
   {
   case OP_TYPE_BOOL: return {Kind::Bool, "bool", 4};
   case OP_TYPE_INT:
      if (type.operands[0] == 32)
         return type.operands[1] ? Scalar{Kind::Int, "int", 4} : Scalar{Kind::Uint, "uint", 4};
      return {Kind::Other, type.operands[1] ? "int" : "uint", type.operands[0] / 8};
   case OP_TYPE_FLOAT: return type.operands[0] == 32 ? Scalar{Kind::Float, "float", 4} : Scalar{Kind::Other, "half", type.operands[0] / 8};
   default: return {};
   }
}

uint32_t GetSize(const Parsed& parsed, uint32_t id, std::optional<uint32_t> matrix_stride, bool row_major, uint32_t depth);

uint32_t GetStructSize(const Parsed& parsed, uint32_t id, const Type& type, uint32_t depth)
{
   uint32_t size = 0;
   for (uint32_t member = 0; member < type.operands.size(); member++)
   {
      const uint32_t offset = parsed.GetMemberDecoration(id, member, OFFSET).value_or(0);
      size = std::max(size, offset + GetSize(parsed, type.operands[member], parsed.GetMemberDecoration(id, member, MATRIX_STRIDE), parsed.GetMemberDecoration(id, member, ROW_MAJOR).has_value(), depth + 1));
   }
   return size;
}

uint32_t GetSize(const Parsed& parsed, uint32_t id, std::optional<uint32_t> matrix_stride, bool row_major, uint32_t depth)
{
   const Type* type = parsed.GetType(id);
   if (!type || !IsComplete(*type) || depth > MAX_DEPTH)
      return 0;
   switch (type->op)
   {
   case OP_TYPE_VECTOR: return GetSize(parsed, type->operands[0], {}, false, depth + 1) * type->operands[1];
   case OP_TYPE_MATRIX:
   {
      const Type* column = parsed.GetType(type->operands[0]);
      const uint32_t rows = column && column->op == OP_TYPE_VECTOR && IsComplete(*column) ? column->operands[1] : 0;
      return matrix_stride.value_or(16) * (row_major ? rows : type->operands[1]);
   }
   case OP_TYPE_ARRAY: return parsed.GetDecoration(id, ARRAY_STRIDE).value_or(16) * parsed.GetConstant(type->operands[1]);
   case OP_TYPE_STRUCT: return GetStructSize(parsed, id, *type, depth);
   default: return DescribeScalar(*type).size;
   }
}

void AddVariables(const Parsed& parsed, uint32_t id, const std::string& prefix, uint32_t base, uint32_t depth, std::vector<Compiler::Variable>& variables)
{
   const Type* type = parsed.GetType(id);
   if (!type || type->op != OP_TYPE_STRUCT || depth > MAX_DEPTH)
      return;
   for (uint32_t member = 0; member < type->operands.size(); member++)
   {
      const auto name = parsed.member_names.find({id, member});
      const std::optional<uint32_t> matrix_stride = parsed.GetMemberDecoration(id, member, MATRIX_STRIDE);
      const bool row_major = parsed.GetMemberDecoration(id, member, ROW_MAJOR).has_value();
      uint32_t member_type = type->operands[member];
      Compiler::Variable variable = {
         .name = prefix + (name != parsed.member_names.end() && !name->second.empty() ? name->second : std::format("m{}", member)),
         .offset = base + parsed.GetMemberDecoration(id, member, OFFSET).value_or(0),
         .size = GetSize(parsed, member_type, matrix_stride, row_major, depth + 1),
      };
      uint32_t stride = 0;
      const Type* element = parsed.GetType(member_type);
      if (element && element->op == OP_TYPE_ARRAY && IsComplete(*element))
      {
         variable.elements = parsed.GetConstant(element->operands[1]);
         stride = parsed.GetDecoration(member_type, ARRAY_STRIDE).value_or(0);
         member_type = element->operands[0];
         element = parsed.GetType(member_type);
      }
      if (!element || !IsComplete(*element))
         continue;
      if (element->op == OP_TYPE_STRUCT && variable.elements == 0)
      {
         AddVariables(parsed, member_type, variable.name + ".", variable.offset, depth + 1, variables);
         continue;
      }
      const Type* scalar = element;
      uint32_t registers = 1;
      if (element->op == OP_TYPE_MATRIX)
      {
         const Type* column = parsed.GetType(element->operands[0]);
         if (column && column->op == OP_TYPE_VECTOR && IsComplete(*column))
         {
            variable.rows = column->operands[1];
            variable.columns = element->operands[1];
            variable.column_major = !row_major;
            registers = row_major ? variable.rows : variable.columns;
            scalar = parsed.GetType(column->operands[0]);
         }
      }
      else if (element->op == OP_TYPE_VECTOR)
      {
         variable.columns = element->operands[1];
         scalar = parsed.GetType(element->operands[0]);
      }
      const Scalar described = scalar && IsComplete(*scalar) ? DescribeScalar(*scalar) : Scalar{};
      variable.kind = described.kind;
      variable.type = element->op == OP_TYPE_STRUCT ? "struct" : std::string(described.name);
      if (element->op == OP_TYPE_MATRIX)
         variable.type += std::format("{}x{}", variable.rows, variable.columns);
      else if (element->op == OP_TYPE_VECTOR)
         variable.type += std::to_string(variable.columns);
      if (variable.elements)
         variable.type += std::format("[{}]", variable.elements);
      // The dev tools print arrays and matrices a 16 byte register per row: raw words for one packed otherwise
      if ((registers > 1 && matrix_stride.value_or(16) != 16) || (variable.elements && stride != registers * 16))
         variable.kind = Compiler::Variable::Kind::Other;
      variables.push_back(std::move(variable));
   }
}

std::optional<ShaderStage> GetStage(uint32_t model)
{
   switch (model)
   {
   case 0: return ShaderStage::Vertex;
   case 1: return ShaderStage::Hull;
   case 2: return ShaderStage::Domain;
   case 3: return ShaderStage::Geometry;
   case 4: return ShaderStage::Pixel;
   case 5: return ShaderStage::Compute;
   case 5267: // TaskNV
   case 5364: return ShaderStage::Amplification;
   case 5268: // MeshNV
   case 5365: return ShaderStage::Mesh;
   default: return std::nullopt;
   }
}

// A storage buffer nothing can write: the variable or every member of its struct says so
bool IsReadOnly(const Parsed& parsed, const Variable& variable, uint32_t struct_id, const Type& type)
{
   if (parsed.GetDecoration(variable.id, NON_WRITABLE))
      return true;
   for (uint32_t member = 0; member < type.operands.size(); member++)
   {
      if (!parsed.GetMemberDecoration(struct_id, member, NON_WRITABLE))
         return false;
   }
   return !type.operands.empty();
}

// Those a value takes, 32 at most: there are no more in the masks
uint32_t CountLocations(const Parsed& parsed, uint32_t id, uint32_t depth)
{
   const Type* type = parsed.GetType(id);
   if (!type || !IsComplete(*type) || depth > MAX_DEPTH)
      return 1;
   uint32_t count = 0;
   switch (type->op)
   {
   case OP_TYPE_VECTOR:
   {
      const Type* scalar = parsed.GetType(type->operands[0]);
      const bool wide = scalar && IsComplete(*scalar) && DescribeScalar(*scalar).size == 8;
      return wide && type->operands[1] > 2 ? 2 : 1;
   }
   case OP_TYPE_MATRIX: count = std::min(type->operands[1], 32u) * CountLocations(parsed, type->operands[0], depth + 1); break;
   case OP_TYPE_ARRAY: count = std::min(parsed.GetConstant(type->operands[1]), 32u) * CountLocations(parsed, type->operands[0], depth + 1); break;
   case OP_TYPE_STRUCT:
      for (const uint32_t member : type->operands)
         count = std::min(count + CountLocations(parsed, member, depth + 1), 32u);
      break;
   default: return 1;
   }
   return std::min(count, 32u);
}

// A bit per location of an input or output
uint32_t GetLocations(const Parsed& parsed, const Variable& variable, uint32_t type_id)
{
   uint32_t locations = 0;
   std::optional<uint32_t> next = parsed.GetDecoration(variable.id, LOCATION);
   const auto add = [&](uint32_t id) {
      const uint32_t count = CountLocations(parsed, id, 0);
      for (uint32_t i = 0; next && i < count && *next < 32; i++)
         locations |= 1u << (*next)++;
   };
   const Type* type = parsed.GetType(type_id);
   // One per vertex of the triangle, all at the same locations
   if (type && type->op == OP_TYPE_ARRAY && IsComplete(*type) && parsed.GetDecoration(variable.id, PER_VERTEX))
   {
      type_id = type->operands[0];
      type = parsed.GetType(type_id);
   }
   if (!type || type->op != OP_TYPE_STRUCT)
   {
      add(type_id);
      return locations;
   }
   // A block's members can have their own, and the others follow the one before
   for (uint32_t member = 0; member < type->operands.size(); member++)
   {
      if (const std::optional<uint32_t> own = parsed.GetMemberDecoration(type_id, member, LOCATION))
         next = own;
      add(type->operands[member]);
   }
   return locations;
}

// A resource that isn't a buffer
Descriptor DescribeOpaque(const Parsed& parsed, const Type& type)
{
   using Kind = Descriptor::Kind;
   using Dimension = Descriptor::Dimension;
   if (type.op == OP_TYPE_SAMPLER)
      return {.kind = Kind::Sampler};
   constexpr std::array DIMENSIONS = {Dimension::_1D, Dimension::_2D, Dimension::_3D, Dimension::Cube};
   constexpr uint32_t DIM_BUFFER = 5;
   const bool is_buffer = type.op == OP_TYPE_IMAGE && type.operands[1] == DIM_BUFFER;
   if (type.op != OP_TYPE_IMAGE || (!is_buffer && type.operands[1] >= DIMENSIONS.size()))
      return {};
   const bool storage = type.operands[5] == 2;
   Descriptor descriptor;
   if (is_buffer)
      descriptor.kind = storage ? Kind::StorageTexelBuffer : Kind::UniformTexelBuffer;
   else
   {
      descriptor.kind = storage ? Kind::StorageImage : Kind::SampledImage;
      descriptor.dimension = DIMENSIONS[type.operands[1]];
      descriptor.arrayed = type.operands[3] != 0;
      descriptor.multisampled = type.operands[4] != 0;
   }
   if (const Type* sampled = parsed.GetType(type.operands[0]); sampled && sampled->op == OP_TYPE_INT && IsComplete(*sampled))
      descriptor.numeric = sampled->operands[1] ? Descriptor::Numeric::Int : Descriptor::Numeric::Uint;
   return descriptor;
}

void AddVariable(const Parsed& parsed, const Variable& variable, Module& module)
{
   using Container::BindingType;
   const Type* pointer = parsed.GetType(variable.type);
   if (!pointer || pointer->op != OP_TYPE_POINTER || !IsComplete(*pointer))
      return;
   if (variable.storage == OUTPUT)
   {
      if (module.stage == ShaderStage::Pixel && !parsed.GetDecoration(variable.id, BUILT_IN))
         module.render_targets |= GetLocations(parsed, variable, pointer->operands[1]);
      return;
   }
   if (variable.storage == INPUT)
   {
      if (module.stage == ShaderStage::Pixel || module.stage == ShaderStage::Vertex)
         module.inputs |= GetLocations(parsed, variable, pointer->operands[1]);
      return;
   }
   uint32_t type_id = pointer->operands[1];
   const Type* type = parsed.GetType(type_id);
   // An array is one binding: its elements don't take the numbers after it, as registers do
   for (uint32_t depth = 0; type && IsComplete(*type) && (type->op == OP_TYPE_ARRAY || type->op == OP_TYPE_RUNTIME_ARRAY) && depth < MAX_DEPTH; depth++)
   {
      type_id = type->operands[0];
      type = parsed.GetType(type_id);
   }
   if (!type || !IsComplete(*type))
      return;
   const uint32_t binding = parsed.GetDecoration(variable.id, BINDING).value_or(0);
   const uint32_t set = parsed.GetDecoration(variable.id, DESCRIPTOR_SET).value_or(0);
   const std::string name = parsed.GetName(variable.id);
   const auto add_block = [&](uint32_t space, uint32_t slot) {
      const uint32_t size = (GetSize(parsed, type_id, {}, false, 0) + 15) & ~15u;
      Compiler::ConstantBuffer buffer = {.name = !name.empty() ? name : parsed.GetName(type_id), .slot = slot, .size = size, .space = space};
      AddVariables(parsed, type_id, "", 0, 0, buffer.variables);
      module.bindings.bindings.push_back({.type = BindingType::ConstantBuffer, .space = space, .base = slot, .count = 1, .size = size});
      module.constant_buffers.push_back(std::move(buffer));
   };
   const auto add = [&](BindingType binding_type) { module.bindings.bindings.push_back({.type = binding_type, .space = set, .base = binding, .count = 1}); };
   if (variable.storage == PUSH_CONSTANT)
   {
      module.push_constants_end = std::max(module.push_constants_end, GetSize(parsed, type_id, {}, false, 0));
      return add_block(PUSH_CONSTANT_SPACE, 0);
   }
   Descriptor descriptor;
   if (variable.storage == STORAGE_BUFFER || (variable.storage == UNIFORM && parsed.GetDecoration(type_id, BUFFER_BLOCK)))
   {
      descriptor.kind = Descriptor::Kind::StorageBuffer;
      add(IsReadOnly(parsed, variable, type_id, *type) ? BindingType::ShaderResource : BindingType::UnorderedAccess);
   }
   else if (variable.storage == UNIFORM)
   {
      descriptor.kind = Descriptor::Kind::UniformBuffer;
      add_block(set, binding);
   }
   else if (variable.storage == UNIFORM_CONSTANT)
   {
      descriptor = DescribeOpaque(parsed, *type);
      if (type->op == OP_TYPE_IMAGE)
         add(type->operands[5] == 2 && type->operands[1] != 6 ? BindingType::UnorderedAccess : BindingType::ShaderResource); // Storage, not a subpass input
      else if (type->op == OP_TYPE_SAMPLED_IMAGE)
         add(BindingType::ShaderResource);
      if (type->op == OP_TYPE_SAMPLER || type->op == OP_TYPE_SAMPLED_IMAGE)
         add(BindingType::Sampler);
   }
   else
      return;
   descriptor.name = name;
   descriptor.space = set;
   descriptor.slot = binding;
   descriptor.array = type_id != pointer->operands[1];
   module.descriptors.push_back(std::move(descriptor));
}

// What a write to an image of one of the types `images`, once R11F_G11F_B10F, lost with the format: no negative values, and an alpha of 1. NaN gives
// 0 and infinity the largest value, which the format itself would keep. Without `keeps_range`, only the alpha of what has none: a write needs as many
// components as the view's format has, and that format's 3 are too few for the new one's. Vulkan allows no write of fewer.
std::vector<uint32_t> PatchUnsignedWrites(std::span<const uint32_t> words, const std::unordered_set<uint32_t>& images, bool keeps_range)
{
   constexpr uint32_t N_CLAMP = 81; // Of GLSL.std.450
   constexpr std::string_view LIBRARY = "GLSL.std.450";
   constexpr float LARGEST = 65024.f; // Of 11 bits

   struct Vector
   {
      uint32_t component = 0; // Its type
      uint32_t count = 0;
   };

   struct Constants
   {
      uint32_t one = 0;
      std::array<uint32_t, 2> limits = {}; // The lowest and the largest color
   };

   std::unordered_set<uint32_t> floats;
   std::unordered_map<uint32_t, Vector> vectors; // Types of 3 and 4 floats
   std::unordered_map<uint32_t, uint32_t> colors; // Of a float's type, that of 4
   std::unordered_set<uint32_t> values; // Images, however a function got them
   std::unordered_map<uint32_t, uint32_t> texels; // To their types, of `vectors`
   std::unordered_map<uint32_t, Constants> constants; // Of a float's type
   bool in_functions = false;
   uint32_t library = 0;
   uint32_t bound = words[BOUND_WORD];
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         break;
      const std::span<const uint32_t> operands = instruction->operands;
      in_functions |= instruction->op == OP_FUNCTION;
      if (instruction->op == OP_EXT_INST_IMPORT && operands.size() > 1 && GetString(operands.subspan(1)) == LIBRARY)
         library = operands[0];
      else if (instruction->op == OP_TYPE_FLOAT && operands.size() >= 2 && operands[1] == 32)
         floats.insert(operands[0]);
      else if (instruction->op == OP_TYPE_VECTOR && operands.size() == 3 && (operands[2] == 3 || operands[2] == 4) && floats.contains(operands[1]))
      {
         vectors.emplace(operands[0], Vector{.component = operands[1], .count = operands[2]});
         if (operands[2] == 4)
            colors.emplace(operands[1], operands[0]);
      }
      // Only an instruction with a result starts with a type, but for the types' own, which come with a new id first. Ahead of the functions, others start with
      // a literal, or go on with one after a type.
      else if (in_functions && operands.size() >= 2 && images.contains(operands[0]))
         values.insert(operands[1]);
      else if (operands.size() >= 2 && vectors.contains(operands[0]))
         texels.emplace(operands[1], operands[0]);
      at = instruction->GetEnd();
   }
   const bool imports = keeps_range && library == 0;
   if (imports)
      library = bound++;
   std::vector<uint32_t> declarations, functions;
   std::vector<uint32_t> patched(words.begin(), words.begin() + HEADER_WORDS);
   in_functions = false;
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         break;
      in_functions |= instruction->op == OP_FUNCTION;
      std::vector<uint32_t>& target = in_functions ? functions : patched;
      if (instruction->op == OP_MEMORY_MODEL && imports)
         Append(target, OP_EXT_INST_IMPORT, {library}, MakeString(LIBRARY));
      const std::span<const uint32_t> operands = instruction->operands;
      const size_t begin = target.size();
      target.insert(target.end(), words.begin() + at, words.begin() + instruction->GetEnd());
      at = instruction->GetEnd();
      constexpr size_t IMAGE = 0, TEXEL = 2;
      if (instruction->op != OP_IMAGE_WRITE || operands.size() <= TEXEL || !values.contains(operands[IMAGE]))
         continue;
      const auto texel = texels.find(operands[TEXEL]);
      if (texel == texels.end())
         continue;
      const auto [component, count] = vectors[texel->second];
      const bool has_alpha = count == 4;
      if (has_alpha && !keeps_range)
         continue;
      const auto [color, is_new] = colors.try_emplace(component, bound);
      if (is_new)
         Append(declarations, OP_TYPE_VECTOR, {bound++, component, 4});
      const auto [constant, added] = constants.try_emplace(component);
      if (added)
      {
         const uint32_t zero = bound++, one = bound++, largest = bound++;
         Append(declarations, OP_CONSTANT, {component, zero, 0});
         Append(declarations, OP_CONSTANT, {component, one, std::bit_cast<uint32_t>(1.f)});
         Append(declarations, OP_CONSTANT, {component, largest, std::bit_cast<uint32_t>(LARGEST)});
         constant->second = {.one = one, .limits = {bound, bound + 1}};
         bound += 2;
         Append(declarations, OP_CONSTANT_COMPOSITE, {color->second, constant->second.limits[0], zero, zero, zero, one});
         Append(declarations, OP_CONSTANT_COMPOSITE, {color->second, constant->second.limits[1], largest, largest, largest, one});
      }
      uint32_t value = operands[TEXEL];
      std::vector<uint32_t> before;
      if (!has_alpha)
      {
         Append(before, OP_COMPOSITE_CONSTRUCT, {color->second, bound, value, constant->second.one});
         value = bound++;
      }
      if (keeps_range)
      {
         Append(before, OP_EXT_INST, {color->second, bound, library, N_CLAMP, value, constant->second.limits[0], constant->second.limits[1]});
         value = bound++;
      }
      target[begin + 1 + TEXEL] = value;
      target.insert(target.begin() + begin, before.begin(), before.end());
   }
   patched.insert(patched.end(), declarations.begin(), declarations.end());
   patched.insert(patched.end(), functions.begin(), functions.end());
   patched[BOUND_WORD] = bound;
   return patched;
}

constexpr uint32_t OP_TYPE_FUNCTION = 33;

// The module without the types that are keys of `same`, and with the earlier ones they map to in their place
std::vector<uint32_t> MergeTypes(std::span<const uint32_t> words, const std::unordered_map<uint32_t, uint32_t>& same)
{
   constexpr uint32_t OP_GROUP_DECORATE = 74, OP_DECORATE_ID = 332, OP_CONSTANT_SIZE_OF = 5129, OP_DECORATE_STRING = 5632;
   std::vector<uint32_t> merged(words.begin(), words.begin() + HEADER_WORDS);
   bool removed = false; // One of the types: what uses it comes later
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         break;
      at = instruction->GetEnd();
      std::vector<uint32_t> operands(instruction->operands.begin(), instruction->operands.end());
      const auto replace = [&](size_t first, size_t count = 1) {
         for (size_t i = first; i < std::min(first + count, operands.size()); i++)
         {
            if (const auto it = same.find(operands[i]); it != same.end())
               operands[i] = it->second;
         }
      };
      switch (instruction->op)
      {
      case OP_NAME:
      case OP_DECORATE:
      case OP_DECORATE_ID:
      case OP_DECORATE_STRING:
         if (!operands.empty() && same.contains(operands[0]))
            continue;
         break;
      case OP_GROUP_DECORATE: std::erase_if(operands, [&](uint32_t target) { return same.contains(target); }); break;
      case OP_TYPE_IMAGE:
      case OP_TYPE_SAMPLED_IMAGE:
      case OP_TYPE_FUNCTION:
         if (!operands.empty() && same.contains(operands[0]))
         {
            removed = true;
            continue;
         }
         if (instruction->op != OP_TYPE_IMAGE)
            replace(1, operands.size());
         break;
      case OP_TYPE_STRUCT: replace(1, operands.size()); break;
      case OP_TYPE_ARRAY:
      case OP_TYPE_RUNTIME_ARRAY: replace(1); break;
      case OP_TYPE_POINTER: replace(2); break; // After the storage class
      case OP_CONSTANT_SIZE_OF: replace(2); break;
      case OP_FUNCTION:
         replace(0);
         replace(3); // After the id and the function control
         break;
      default:
         // The type of a result. Without one it's an id too, but for what comes ahead of the types.
         if (removed)
            replace(0);
         break;
      }
      Append(merged, instruction->op, {}, operands);
   }
   return merged;
}
} // namespace

std::span<const uint32_t> GetWords(std::span<const uint8_t> bytecode)
{
   const std::span words(reinterpret_cast<const uint32_t*>(bytecode.data()), bytecode.size() / sizeof(uint32_t));
   const bool is_spirv = words.size() >= HEADER_WORDS && words.size_bytes() == bytecode.size() && words.front() == MAGIC;
   return is_spirv ? words : std::span<const uint32_t>();
}

bool IsSpirv(std::span<const uint8_t> bytecode)
{
   return !GetWords(bytecode).empty();
}

std::optional<Module> Reflect(std::span<const uint8_t> bytecode, std::optional<ShaderStage> stage)
{
   const std::span<const uint32_t> words = GetWords(bytecode);
   const std::optional<Parsed> parsed = !words.empty() ? Parse(words) : std::nullopt;
   if (!parsed)
      return std::nullopt;
   const auto entry = std::ranges::find_if(parsed->entry_points, [&](const EntryPoint& other) { return !stage || GetStage(other.model) == stage; });
   if (stage && entry == parsed->entry_points.end())
      return std::nullopt;
   Module module;
   if (entry != parsed->entry_points.end())
   {
      module.stage = GetStage(entry->model);
      module.entry_point = entry->name;
   }
   for (const EntryPoint& other : parsed->entry_points)
   {
      if (const std::optional<ShaderStage> known = GetStage(other.model))
         module.stages.Set(*known);
   }
   for (const Variable& variable : parsed->variables)
   {
      // Another entry point's
      if ((variable.storage == INPUT || variable.storage == OUTPUT) && entry != parsed->entry_points.end() && !entry->interface_ids.contains(variable.id))
         continue;
      AddVariable(*parsed, variable, module);
   }
   module.bindings.found = true;
   return module;
}

std::string GetTarget(ShaderStage stage)
{
   constexpr std::array<std::string_view, 8> PREFIXES = {"vs", "hs", "ds", "gs", "ps", "cs", "as", "ms"};
   return std::format("{}_spirv", PREFIXES[size_t(stage)]);
}

std::filesystem::path FindSdkFile(std::wstring_view name)
{
   wchar_t sdk[MAX_PATH] = {};
   const DWORD length = GetEnvironmentVariableW(L"VULKAN_SDK", sdk, MAX_PATH);
   if (length == 0 || length >= MAX_PATH)
      return {};
   std::filesystem::path path = std::filesystem::path(sdk) / L"Bin" / name;
   std::error_code error;
   return std::filesystem::is_regular_file(path, error) ? path : std::filesystem::path();
}

std::optional<std::string> Disassemble(std::span<const uint8_t> bytecode)
{
   constexpr uint32_t UNIVERSAL_1_6 = 24; // The newest version reads the older ones
   constexpr uint32_t INDENT = 1 << 3, NO_HEADER = 1 << 5, FRIENDLY_NAMES = 1 << 6;
   const Tools& tools = GetTools();
   const std::span<const uint32_t> words = GetWords(bytecode);
   if (words.empty() || !tools.create_context || !tools.destroy_context || !tools.to_text || !tools.destroy_text)
      return std::nullopt;
   void* const context = tools.create_context(UNIVERSAL_1_6);
   if (!context)
      return std::nullopt;
   Text* text = nullptr;
   std::optional<std::string> result;
   if (tools.to_text(context, words.data(), words.size(), INDENT | NO_HEADER | FRIENDLY_NAMES, &text, nullptr) == 0 && text)
      result.emplace(text->data, text->size);
   if (text)
      tools.destroy_text(text);
   tools.destroy_context(context);
   return result;
}

std::expected<std::vector<uint32_t>, std::string> RemoveStorageFormats(std::span<const uint32_t> words, std::span<const uint32_t> formats, bool keeps_range)
{
   constexpr size_t DIM = 2, SAMPLED = 6, FORMAT = 7; // OpTypeImage's operands
   constexpr uint32_t SUBPASS_DATA = 6; // Of DIM
   constexpr uint32_t STORAGE = 2; // Of SAMPLED
   constexpr uint32_t R11F_G11F_B10F = 8; // Of FORMAT
   if (words.size() <= HEADER_WORDS || words[0] != MAGIC)
      return {};
   constexpr uint32_t OP_TYPE_UNTYPED_POINTER = 4417;
   std::map<std::vector<uint32_t>, uint32_t> types; // Of the kinds no two can be the same of, with their instruction in place of their id, to that id
   std::unordered_map<uint32_t, uint32_t> same; // The later ones of those that are without the formats, to the first
   std::vector<uint32_t> missing = {55, 56}; // StorageImageReadWithoutFormat, StorageImageWriteWithoutFormat
   std::unordered_set<uint32_t> changed_images; // Types that lose their format
   std::unordered_set<uint32_t> unsigned_images; // Those of R11F_G11F_B10F
   bool has_untyped_pointers = false;
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         return std::unexpected("it's cut short");
      if (instruction->op == OP_FUNCTION)
         break;
      const std::span<const uint32_t> operands = instruction->operands;
      at = instruction->GetEnd();
      if (instruction->op == OP_CAPABILITY && !operands.empty())
         std::erase(missing, operands[0]);
      has_untyped_pointers |= instruction->op == OP_TYPE_UNTYPED_POINTER;
      const bool is_image = instruction->op == OP_TYPE_IMAGE && operands.size() > FORMAT;
      if (!is_image && ((instruction->op != OP_TYPE_SAMPLED_IMAGE && instruction->op != OP_TYPE_FUNCTION) || operands.empty()))
         continue;
      std::vector<uint32_t> type(operands.begin(), operands.end());
      type[0] = instruction->op;
      if (is_image && operands[SAMPLED] == STORAGE && operands[DIM] != SUBPASS_DATA && std::ranges::contains(formats, operands[FORMAT]))
      {
         changed_images.insert(operands[0]);
         if (operands[FORMAT] == R11F_G11F_B10F)
            unsigned_images.insert(operands[0]);
         type[FORMAT] = 0;
      }
      for (size_t i = 1; !is_image && i < type.size(); i++)
      {
         if (const auto it = same.find(type[i]); it != same.end())
            type[i] = it->second;
      }
      const auto [first, added] = types.try_emplace(std::move(type), operands[0]);
      if (!added && (is_image || !same.empty()))
         same.emplace(operands[0], first->second);
   }
   if (changed_images.empty())
      return {};
   if (!same.empty() && has_untyped_pointers)
      return std::unexpected("it declares the same image with and without a format, and has untyped pointers");
   // While the types still tell the images apart
   std::vector<uint32_t> patched = unsigned_images.empty() ? std::vector<uint32_t>(words.begin(), words.end()) : PatchUnsignedWrites(words, unsigned_images, keeps_range);
   for (size_t at = HEADER_WORDS; at < patched.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(patched, at);
      if (!instruction || instruction->op == OP_FUNCTION)
         break;
      if (instruction->op == OP_TYPE_IMAGE && instruction->operands.size() > FORMAT && changed_images.contains(instruction->operands[0]))
         patched[at + 1 + FORMAT] = 0;
      at = instruction->GetEnd();
   }
   if (!same.empty())
      patched = MergeTypes(patched, same);
   std::vector<uint32_t> capabilities;
   for (const uint32_t capability : missing)
      capabilities.insert(capabilities.end(), {(2u << 16) | OP_CAPABILITY, capability});
   patched.insert(patched.begin() + HEADER_WORDS, capabilities.begin(), capabilities.end());
   return patched;
}
} // namespace Spirv
} // namespace Shaders
} // namespace Luma
