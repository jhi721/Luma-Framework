#include "Shaders/ShaderMotionVectorsSpirv.hpp"

#include <algorithm>
#include <bit>
#include <format>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Shaders/ShaderSpirvInstructions.hpp"

namespace Luma {
namespace Shaders {
namespace Patching {
namespace {
using Spirv::Append;
using Spirv::BOUND_WORD;
using Spirv::GetString;
using Spirv::HEADER_WORDS;
using Spirv::Instruction;
using Spirv::MakeString;
using Words = std::vector<uint32_t>;
using Error = std::unexpected<std::string>;

constexpr size_t VERSION_WORD = 1;
constexpr uint32_t VERSION_1_3 = 0x10300, VERSION_1_4 = 0x10400;
constexpr uint32_t VERTEX = 0, FRAGMENT = 4;

enum Op : uint32_t
{
   UNDEF = 1,
   SOURCE_CONTINUED = 2,
   MEMBER_NAME = 6,
   STRING = 7,
   LINE = 8,
   EXTENSION = 10,
   EXT_INST_IMPORT = 11,
   EXT_INST = 12,
   MEMORY_MODEL = 14,
   ENTRY_POINT = 15,
   EXECUTION_MODE = 16,
   CAPABILITY = 17,
   TYPE_VOID = 19,
   TYPE_BOOL = 20,
   TYPE_INT = 21,
   TYPE_FLOAT = 22,
   TYPE_VECTOR = 23,
   TYPE_MATRIX = 24,
   TYPE_IMAGE = 25,
   TYPE_SAMPLED_IMAGE = 27,
   TYPE_ARRAY = 28,
   TYPE_STRUCT = 30,
   TYPE_POINTER = 32,
   TYPE_FUNCTION = 33,
   CONSTANT = 43,
   FUNCTION = 54,
   FUNCTION_PARAMETER = 55,
   FUNCTION_END = 56,
   FUNCTION_CALL = 57,
   VARIABLE = 59,
   LOAD = 61,
   STORE = 62,
   COPY_MEMORY = 63,
   COPY_MEMORY_SIZED = 64,
   ACCESS_CHAIN = 65,
   IN_BOUNDS_ACCESS_CHAIN = 66,
   DECORATE = 71,
   MEMBER_DECORATE = 72,
   DECORATION_GROUP = 73,
   GROUP_DECORATE = 74,
   GROUP_MEMBER_DECORATE = 75,
   COMPOSITE_CONSTRUCT = 80,
   COMPOSITE_EXTRACT = 81,
   COPY_OBJECT = 83,
   CONVERT_TO_POINTER = 120,
   BITCAST = 124,
   I_ADD = 128,
   F_SUB = 131,
   F_MUL = 133,
   F_DIV = 136,
   DOT = 148,
   I_NOT_EQUAL = 171,
   PHI = 245,
   SELECTION_MERGE = 247,
   LABEL = 248,
   BRANCH = 249,
   BRANCH_CONDITIONAL = 250,
   SWITCH = 251,
   RETURN = 253,
   NO_LINE = 317,
   MODULE_PROCESSED = 330,
   EXECUTION_MODE_ID = 331,
   DECORATE_ID = 332,
   DECORATE_STRING = 5632,
   MEMBER_DECORATE_STRING = 5633,
};

enum Class : uint32_t
{
   UNIFORM_CONSTANT = 0,
   INPUT = 1,
   UNIFORM = 2,
   OUTPUT = 3,
   PRIVATE = 6,
   FUNCTION_CLASS = 7,
   PUSH_CONSTANT = 9,
   STORAGE_BUFFER = 12,
   PHYSICAL_STORAGE_BUFFER = 5349,
};

enum BuiltIn : uint32_t
{
   POSITION = 0,
   CLIP_DISTANCE = 3,
   CULL_DISTANCE = 4,
   LAYER = 9,
   VIEWPORT_INDEX = 10,
   VERTEX_INDEX = 42,
   INSTANCE_INDEX = 43,
   BASE_VERTEX = 4424,
   BASE_INSTANCE = 4425,
   VIEW_INDEX = 4440,
};

enum MoreDecorations : uint32_t
{
   BLOCK = 2,
   INVARIANT = 18,
};

// The words of a string at the start of `operands`, with the one its zero byte is in. All of them without one.
size_t GetStringWords(std::span<const uint32_t> operands)
{
   const auto end = std::ranges::find_if(operands, [](uint32_t word) { return ((word - 0x01010101u) & ~word & 0x80808080u) != 0; });
   return size_t(end - operands.begin()) + (end != operands.end());
}

// Debug information goes with the functions it describes
bool IsDebug(uint32_t op)
{
   return (op >= SOURCE_CONTINUED && op <= LINE) || op == NO_LINE || op == MODULE_PROCESSED;
}

// Where the ids of an instruction in a function are: the first `ids` operands, then a literal (`masked`: the rest are ids again)
struct Operands
{
   bool known = false;
   size_t ids = SIZE_MAX;
   bool masked = false; // Image operands and group operations
   size_t result = SIZE_MAX; // The operand that is the result's id. 1: the one before it is its type.
};

// The instructions of vertex shaders. One that isn't here is refused: its literals could be taken for ids.
Operands GetOperands(uint32_t op)
{
   constexpr size_t ALL = SIZE_MAX, NONE = SIZE_MAX;
   const auto between = [op](uint32_t first, uint32_t last) { return op >= first && op <= last; };
   switch (op)
   {
   case FUNCTION_PARAMETER:
   case FUNCTION_CALL:
   case UNDEF:
   case PHI: return {true, ALL, false, 1};
   case VARIABLE: return {true, 2, true, 1};
   case EXT_INST: return {true, 3, true, 1};
   case LOAD:
   case 68: // Array length
   case COMPOSITE_EXTRACT: return {true, 3, false, 1};
   case 79: // Vector shuffle
   case 82: // Composite insert
   case 4450: // The integer dot products
   case 4451:
   case 4452: return {true, 4, false, 1};
   case 4453: // The accumulating ones
   case 4454:
   case 4455: return {true, 5, false, 1};
   case STORE:
   case COPY_MEMORY:
   case 246: return {true, 2, false, NONE}; // Loop merge
   case COPY_MEMORY_SIZED:
   case BRANCH_CONDITIONAL: return {true, 3, false, NONE};
   case SELECTION_MERGE: return {true, 1, false, NONE};
   case SWITCH: return {true, 2, false, NONE}; // Its cases are for the caller
   case LABEL: return {true, ALL, false, 0};
   case BRANCH:
   case RETURN:
   case 254: // Return a value
   case 255: return {true, ALL, false, NONE}; // Unreachable
   case 87: // Image samples
   case 88:
   case 91:
   case 92:
   case 95: // Fetch and read
   case 98: return {true, 4, true, 1};
   case 89: // The depth compares and the gathers
   case 90:
   case 93:
   case 94:
   case 96:
   case 97: return {true, 5, true, 1};
   case 342: return {true, 3, true, 1}; // Ballot bit count
   default: break;
   }
   // Access chains, conversions, arithmetic, comparisons, bits, image queries, atomic loads, group votes
   if (between(65, 67) || between(69, 70) || between(77, 78) || op == COMPOSITE_CONSTRUCT || between(83, 84) || op == 86 || between(100, 107) || between(109, 120) || op == 124 ||
      between(126, 152) || between(154, 191) || between(194, 205) || op == 227 || between(333, 341) || between(343, 348) || between(365, 366) || between(400, 403))
      return {true, ALL, false, 1};
   if (between(349, 364)) // Group arithmetic
      return {true, 3, true, 1};
   return {};
}

// How many a type has at least, with its id
size_t CountTypeOperands(uint32_t op)
{
   switch (op)
   {
   case TYPE_FLOAT:
   case TYPE_SAMPLED_IMAGE:
   case TYPE_FUNCTION: return 2;
   case TYPE_INT:
   case TYPE_VECTOR:
   case TYPE_MATRIX:
   case TYPE_ARRAY:
   case TYPE_POINTER: return 3;
   default: return 1;
   }
}

struct Type
{
   uint32_t op = 0;
   std::span<const uint32_t> operands; // After the result id
};

// Of a structure's member that is a matrix or an array of them, and of the matrix' columns
struct MatrixLayout
{
   uint32_t stride = 0;
   bool row_major = false;
};

struct Place
{
   uint32_t offset = 0; // In bytes
   MatrixLayout matrix;
};

struct Variable
{
   uint32_t id = 0;
   uint32_t type = 0; // The pointer's
   uint32_t storage = 0;
   std::span<const uint32_t> initializer;
};

struct Function
{
   size_t begin = 0, end = 0; // Words
   std::vector<uint32_t> calls;
};

// A run of the entry point: its ids by the original's
using Ids = std::unordered_map<uint32_t, uint32_t>;

struct Patcher
{
   std::span<const uint32_t> words;
   const SpirvMotionVectorOptions& options;
   uint32_t version = 0;
   uint32_t bound = 0;
   uint32_t entry_function = 0;
   std::vector<uint32_t> interface_ids;
   std::vector<Instruction> globals;
   std::unordered_map<uint32_t, Type> types;
   std::unordered_map<uint32_t, uint32_t> constants; // The first word of the integers'
   std::unordered_map<uint32_t, std::vector<Instruction>> decorations; // By target
   std::vector<Variable> variables;
   std::unordered_map<uint32_t, Function> functions;
   std::vector<uint32_t> reachable; // Functions, the entry point first
   std::unordered_set<uint32_t> used; // Ids in them
   std::unordered_set<uint32_t> debug_sets; // Of extended instructions
   std::unordered_set<uint32_t> capabilities;
   std::unordered_set<uint32_t> kept; // Outputs of the original that the wrapper writes

   Words annotations, declarations, code; // Added
   std::vector<uint32_t> added_interface;
   std::vector<std::pair<Words, uint32_t>> added_types;
   Ids plain_structs; // Copies of structs without their decorations
   SpirvMotionVectors result;

   Error Refuse(std::string reason) const { return Error(std::move(reason)); }

   std::optional<uint32_t> GetDecoration(uint32_t id, uint32_t decoration) const
   {
      const auto it = decorations.find(id);
      if (it == decorations.end())
         return std::nullopt;
      for (const Instruction& instruction : it->second)
      {
         if (instruction.op == DECORATE && instruction.operands[1] == decoration)
            return instruction.operands.size() > 2 ? instruction.operands[2] : 0;
      }
      return std::nullopt;
   }

   std::optional<uint32_t> GetMemberDecoration(uint32_t type, uint32_t member, uint32_t decoration) const
   {
      const auto it = decorations.find(type);
      if (it == decorations.end())
         return std::nullopt;
      for (const Instruction& instruction : it->second)
      {
         if (instruction.op == MEMBER_DECORATE && instruction.operands[1] == member && instruction.operands[2] == decoration)
            return instruction.operands.size() > 3 ? instruction.operands[3] : 0;
      }
      return std::nullopt;
   }

   const Type* GetType(uint32_t id, uint32_t op) const
   {
      const auto it = types.find(id);
      return it != types.end() && it->second.op == op ? &it->second : nullptr;
   }

   bool HasBuiltIns(uint32_t type) const
   {
      const auto it = decorations.find(type);
      return it != decorations.end() &&
         std::ranges::any_of(it->second, [](const Instruction& instruction) { return instruction.op == MEMBER_DECORATE && instruction.operands[2] == Spirv::BUILT_IN; });
   }

   // The module's own, if it has it: it can't have two of the plain types
   uint32_t AddType(uint32_t op, Words operands)
   {
      for (const auto& [id, type] : types)
      {
         if (type.op == op && std::ranges::equal(type.operands, operands) && !decorations.contains(id))
            return id;
      }
      operands.insert(operands.begin(), op);
      if (const auto added = std::ranges::find(added_types, operands, &std::pair<Words, uint32_t>::first); added != added_types.end())
         return added->second;
      const uint32_t id = bound++;
      Append(declarations, op, {id}, std::span(operands).subspan(1));
      added_types.push_back({std::move(operands), id});
      return id;
   }

   uint32_t AddConstant(uint32_t type, uint32_t value)
   {
      const uint32_t id = bound++;
      Append(declarations, CONSTANT, {type, id, value});
      return id;
   }

   uint32_t AddVariable(uint32_t pointer_type, uint32_t storage, std::span<const uint32_t> initializer = {})
   {
      const uint32_t id = bound++;
      Append(declarations, VARIABLE, {pointer_type, id, storage}, initializer);
      if (version >= VERSION_1_4 || storage == INPUT || storage == OUTPUT)
         added_interface.push_back(id);
      return id;
   }

   // The type without the decorations of a stage's output, for a variable that is none
   uint32_t GetPlainType(uint32_t type)
   {
      const Type* structure = GetType(type, TYPE_STRUCT);
      if (!structure)
         return type;
      const auto [it, added] = plain_structs.try_emplace(type, 0);
      if (added)
      {
         it->second = bound++;
         Append(declarations, TYPE_STRUCT, {it->second}, structure->operands);
      }
      return it->second;
   }

   std::expected<void, std::string> Parse();
   std::expected<uint32_t, std::string> CountLocations(uint32_t type) const;
   std::expected<uint32_t, std::string> GetLocationsEnd(const Variable& variable) const;
   bool HasDistances(uint32_t built_in) const;
   std::expected<void, std::string> KeepOutput(const Variable& variable, uint32_t copy);
   MatrixLayout GetMatrixLayout(uint32_t structure, uint32_t index) const;
   std::optional<uint32_t> GetSize(uint32_t type, const MatrixLayout& layout = {}) const;
   std::optional<Place> FindMember(uint32_t type, std::span<const uint32_t> indices) const;
   void AddPushedFloats(uint32_t type, const Place& place);
   std::expected<void, std::string> CheckFunction(const Function& function);
   std::expected<Words, std::string> CopyFunction(const Function& function, const Ids& shared, const Ids& pointers, uint32_t id);
   std::expected<void, std::string> Patch();
   Words Assemble(uint32_t wrapper) const;
};

std::expected<void, std::string> Patcher::Parse()
{
   if (words.size() <= HEADER_WORDS || words[0] != Spirv::MAGIC)
      return Refuse("not SPIR-V");
   version = words[VERSION_WORD];
   bound = words[BOUND_WORD];
   bool found = false;
   Function* function = nullptr;
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> read = Spirv::ReadInstruction(words, at);
      if (!read)
         return Refuse("the module is cut short");
      const Instruction& instruction = *read;
      at = instruction.GetEnd();
      const std::span<const uint32_t> operands = instruction.operands;
      if (instruction.op == FUNCTION)
      {
         if (operands.size() != 4)
            return Refuse("a broken function");
         function = &functions[operands[1]];
         function->begin = instruction.begin;
      }
      if (function)
      {
         if (instruction.op == FUNCTION_CALL && operands.size() >= 3)
            function->calls.push_back(operands[2]);
         if (instruction.op == FUNCTION_END)
         {
            function->end = at;
            function = nullptr;
         }
         continue;
      }
      if (IsDebug(instruction.op))
         continue;
      switch (instruction.op)
      {
      case EXECUTION_MODE:
      case EXECUTION_MODE_ID:
         if (operands.empty())
            return Refuse("a broken execution mode");
         break;
      case EXT_INST_IMPORT:
         if (operands.empty())
            return Refuse("a broken import");
         if (operands.size() > 1 && (GetString(operands.subspan(1)).starts_with("NonSemantic.") || GetString(operands.subspan(1)).starts_with("OpenCL.DebugInfo")))
            debug_sets.insert(operands[0]);
         break;
      case EXT_INST: continue; // Outside of functions they only describe
      case CAPABILITY:
         if (!operands.empty())
            capabilities.insert(operands[0]);
         break;
      case ENTRY_POINT:
         if (operands.size() >= 3 && operands[0] == VERTEX && !found && GetString(operands.subspan(2)) == options.entry_point)
         {
            found = true;
            entry_function = operands[1];
            const std::span<const uint32_t> ids = operands.subspan(2 + GetStringWords(operands.subspan(2)));
            interface_ids.assign(ids.begin(), ids.end());
         }
         continue; // Written anew
      case DECORATION_GROUP:
      case GROUP_DECORATE:
      case GROUP_MEMBER_DECORATE: return Refuse("decoration groups");
      case DECORATE:
      case DECORATE_ID:
      case DECORATE_STRING:
      case MEMBER_DECORATE:
      case MEMBER_DECORATE_STRING:
         if (operands.size() < (instruction.op == MEMBER_DECORATE || instruction.op == MEMBER_DECORATE_STRING ? 3u : 2u) ||
            (instruction.op == DECORATE && operands[1] == Spirv::LOCATION && operands.size() < 3))
            return Refuse("a broken decoration");
         decorations[operands[0]].push_back(instruction);
         break;
      case CONSTANT:
         if (operands.size() >= 3)
            constants[operands[1]] = operands[2];
         break;
      case VARIABLE:
         if (operands.size() < 3)
            return Refuse("a broken variable");
         variables.push_back({operands[1], operands[0], operands[2], operands.subspan(3)});
         break;
      default:
         if (instruction.op >= TYPE_VOID && instruction.op <= TYPE_FUNCTION)
         {
            // What it's made of comes before it, so no type can contain itself
            const bool is_composite = instruction.op == TYPE_VECTOR || instruction.op == TYPE_MATRIX || instruction.op == TYPE_ARRAY;
            if (operands.size() < CountTypeOperands(instruction.op) || (is_composite && !types.contains(operands[1])) ||
               !types.try_emplace(operands[0], instruction.op, operands.subspan(1)).second)
               return Refuse("a broken type");
         }
         break;
      }
      globals.push_back(instruction);
   }
   if (function)
      return Refuse("the module is cut short");
   if (!found || !functions.contains(entry_function))
      return Refuse(std::format("no vertex shader \"{}\"", options.entry_point));
   for (const Variable& variable : variables)
   {
      const Type* pointer = GetType(variable.type, TYPE_POINTER);
      if (!pointer || pointer->operands.size() != 2 || pointer->operands[0] != variable.storage)
         return Refuse("a variable without a type");
   }
   reachable.push_back(entry_function);
   for (size_t i = 0; i < reachable.size(); i++)
   {
      for (const uint32_t call : functions[reachable[i]].calls)
      {
         if (call == entry_function || !functions.contains(call))
            return Refuse("a broken call");
         if (!std::ranges::contains(reachable, call))
            reachable.push_back(call);
      }
   }
   return {};
}

std::expected<uint32_t, std::string> Patcher::CountLocations(uint32_t type) const
{
   if (const Type* array = GetType(type, TYPE_ARRAY))
   {
      const auto length = constants.find(array->operands[1]);
      const std::expected<uint32_t, std::string> element = CountLocations(array->operands[0]);
      if (!element || length == constants.end())
         return Refuse("a vertex attribute of an unknown size");
      return *element * length->second;
   }
   if (const Type* matrix = GetType(type, TYPE_MATRIX))
      return CountLocations(matrix->operands[0]).transform([&](uint32_t column) { return column * matrix->operands[1]; });
   if (const Type* vector = GetType(type, TYPE_VECTOR))
      return CountLocations(vector->operands[0]);
   const auto scalar = types.find(type);
   if (scalar == types.end() || (scalar->second.op != TYPE_FLOAT && scalar->second.op != TYPE_INT) || scalar->second.operands[0] > 32)
      return Refuse("a vertex attribute of 64 bits or a struct");
   return 1;
}

// After the last location of an output, 0 for a built-in one
std::expected<uint32_t, std::string> Patcher::GetLocationsEnd(const Variable& variable) const
{
   const uint32_t content = GetType(variable.type, TYPE_POINTER)->operands[1];
   const std::optional<uint32_t> location = GetDecoration(variable.id, Spirv::LOCATION);
   const auto get_end = [&](uint32_t first, uint32_t type) { return CountLocations(type).transform([&](uint32_t count) { return first + count; }); };
   const Type* structure = GetType(content, TYPE_STRUCT);
   if (!structure)
      return location ? get_end(*location, content) : 0;
   uint32_t next = location.value_or(0), end = 0;
   for (uint32_t i = 0; i < structure->operands.size(); i++)
   {
      const std::optional<uint32_t> own = GetMemberDecoration(content, i, Spirv::LOCATION);
      if (!own && !location)
         continue;
      const std::expected<uint32_t, std::string> last = get_end(own.value_or(next), structure->operands[i]);
      if (!last)
         return last;
      next = *last;
      end = std::max(end, next);
   }
   return end;
}

// Compilers declare the built-in outputs without writing them, but not what these need
bool Patcher::HasDistances(uint32_t built_in) const
{
   constexpr uint32_t CLIP_DISTANCES = 32, CULL_DISTANCES = 33;
   return (built_in == CLIP_DISTANCE && capabilities.contains(CLIP_DISTANCES)) || (built_in == CULL_DISTANCE && capabilities.contains(CULL_DISTANCES));
}

// From the first run's `copy`, in the wrapper
std::expected<void, std::string> Patcher::KeepOutput(const Variable& variable, uint32_t copy)
{
   const uint32_t content = GetType(variable.type, TYPE_POINTER)->operands[1];
   const auto load = [&](uint32_t type, uint32_t pointer) {
      const uint32_t value = bound++;
      Append(code, LOAD, {type, value, pointer});
      return value;
   };
   const Type* structure = GetType(content, TYPE_STRUCT);
   if (!structure)
   {
      const std::optional<uint32_t> built_in = GetDecoration(variable.id, Spirv::BUILT_IN);
      if (built_in ? !HasDistances(*built_in) : !GetDecoration(variable.id, Spirv::LOCATION))
         return {};
      if (GetType(content, TYPE_ARRAY) && GetType(GetType(content, TYPE_ARRAY)->operands[0], TYPE_STRUCT))
         return Refuse("an array of output blocks");
      kept.insert(variable.id);
      Append(code, STORE, {variable.id, load(content, copy)});
      return {};
   }
   const bool built_in = HasBuiltIns(content);
   for (uint32_t i = 0; i < structure->operands.size(); i++)
   {
      const uint32_t type = structure->operands[i];
      const std::optional<uint32_t> what = GetMemberDecoration(content, i, Spirv::BUILT_IN);
      if (built_in && (!what || !HasDistances(*what)))
         continue; // The wrapper has a position of its own
      const uint32_t index = AddConstant(AddType(TYPE_INT, {32, 1}), i), from = bound++;
      Append(code, ACCESS_CHAIN, {AddType(TYPE_POINTER, {PRIVATE, type}), from, copy, index});
      const uint32_t pointer = AddType(TYPE_POINTER, {OUTPUT, type});
      uint32_t to = 0;
      if (built_in)
      {
         to = AddVariable(pointer, OUTPUT);
         Append(annotations, DECORATE, {to, Spirv::BUILT_IN, *what});
      }
      else
      {
         kept.insert(variable.id);
         to = bound++;
         Append(code, ACCESS_CHAIN, {pointer, to, variable.id, index});
      }
      Append(code, STORE, {to, load(type, from)});
   }
   return {};
}

MatrixLayout Patcher::GetMatrixLayout(uint32_t structure, uint32_t index) const
{
   return {GetMemberDecoration(structure, index, Spirv::MATRIX_STRIDE).value_or(0), GetMemberDecoration(structure, index, Spirv::ROW_MAJOR).has_value()};
}

// In memory, by the layout it's decorated with. None for one without an end, or that is only known with the specialization.
std::optional<uint32_t> Patcher::GetSize(uint32_t type, const MatrixLayout& layout) const
{
   constexpr uint32_t MAX_SIZE = 1 << 28;
   const auto it = types.find(type);
   if (it == types.end())
      return std::nullopt;
   const std::span<const uint32_t> operands = it->second.operands;
   switch (it->second.op)
   {
   case TYPE_INT:
   case TYPE_FLOAT: return operands[0] / 8;
   case TYPE_POINTER: return uint32_t(sizeof(uint64_t));
   case TYPE_VECTOR: return GetSize(operands[0]).transform([&](uint32_t size) { return layout.row_major ? layout.stride * (operands[1] - 1) + size : size * operands[1]; });
   case TYPE_MATRIX:
   {
      const Type* column = GetType(operands[0], TYPE_VECTOR);
      if (!column || layout.stride == 0)
         return std::nullopt;
      return layout.stride * (layout.row_major ? column->operands[1] : operands[1]);
   }
   case TYPE_ARRAY:
   {
      const auto length = constants.find(operands[1]);
      const std::optional<uint32_t> stride = GetDecoration(type, Spirv::ARRAY_STRIDE);
      if (length == constants.end() || !stride || uint64_t(length->second) * *stride > MAX_SIZE)
         return std::nullopt;
      return length->second * *stride;
   }
   case TYPE_STRUCT:
   {
      uint32_t size = 0;
      for (uint32_t i = 0; i < operands.size(); i++)
      {
         const std::optional<uint32_t> offset = GetMemberDecoration(type, i, Spirv::OFFSET);
         const std::optional<uint32_t> member = GetSize(operands[i], GetMatrixLayout(type, i));
         if (!offset || !member || *offset > MAX_SIZE || *member > MAX_SIZE)
            return std::nullopt;
         size = std::max(size, *offset + *member);
      }
      return size;
   }
   default: return std::nullopt;
   }
}

// None for a member that the shader calculates
std::optional<Place> Patcher::FindMember(uint32_t type, std::span<const uint32_t> indices) const
{
   Place place;
   for (const uint32_t id : indices)
   {
      const auto constant = constants.find(id);
      const auto found = types.find(type);
      if (constant == constants.end() || found == types.end())
         return std::nullopt;
      const uint32_t index = constant->second;
      const std::span<const uint32_t> operands = found->second.operands;
      std::optional<uint32_t> step;
      switch (found->second.op)
      {
      case TYPE_STRUCT:
         if (index >= operands.size())
            return std::nullopt;
         step = GetMemberDecoration(type, index, Spirv::OFFSET);
         place.matrix = GetMatrixLayout(type, index);
         break;
      case TYPE_ARRAY: step = GetDecoration(type, Spirv::ARRAY_STRIDE); break;
      case TYPE_MATRIX:
      case TYPE_VECTOR:
         if (index >= operands[1])
            return std::nullopt;
         // The columns of a row major matrix are next to each other, their components a stride apart
         if ((found->second.op == TYPE_MATRIX) != place.matrix.row_major)
         {
            step = place.matrix.stride;
         }
         else
         {
            const Type* column = GetType(operands[0], TYPE_VECTOR);
            step = GetSize(column ? column->operands[0] : operands[0]);
         }
         break;
      default: break;
      }
      if (!step)
         return std::nullopt;
      const bool is_member = found->second.op == TYPE_STRUCT;
      place.offset += is_member ? *step : *step * index;
      type = operands[is_member ? index : 0];
   }
   return place;
}

// Those of what is loaded from a place in the push constants
void Patcher::AddPushedFloats(uint32_t type, const Place& place)
{
   constexpr uint32_t MAX_ELEMENTS = 64;
   if (const Type* structure = GetType(type, TYPE_STRUCT))
   {
      for (uint32_t i = 0; i < structure->operands.size(); i++)
      {
         if (const std::optional<uint32_t> offset = GetMemberDecoration(type, i, Spirv::OFFSET))
            AddPushedFloats(structure->operands[i], {place.offset + *offset, GetMatrixLayout(type, i)});
      }
      return;
   }
   if (const Type* array = GetType(type, TYPE_ARRAY))
   {
      const auto length = constants.find(array->operands[1]);
      const std::optional<uint32_t> stride = GetDecoration(type, Spirv::ARRAY_STRIDE);
      for (uint32_t i = 0; stride && length != constants.end() && i < std::min(length->second, MAX_ELEMENTS); i++)
         AddPushedFloats(array->operands[0], {place.offset + *stride * i, place.matrix});
      return;
   }
   uint32_t component = type;
   for (const uint32_t op : {TYPE_MATRIX, TYPE_VECTOR})
   {
      if (const Type* outer = GetType(component, op))
         component = outer->operands[0];
   }
   const std::optional<uint32_t> size = GetSize(type, place.matrix);
   if (!GetType(component, TYPE_FLOAT) || !size)
      return;
   const SpirvMotionVectors::PushedFloats floats = {place.offset, *size};
   if (!std::ranges::contains(result.pushed_floats, floats))
      result.pushed_floats.push_back(floats);
}

// That it can run twice with other variables
std::expected<void, std::string> Patcher::CheckFunction(const Function& function)
{
   std::unordered_map<uint32_t, uint32_t> result_types;
   std::unordered_map<uint32_t, Place> pushed; // Of what the pointers to push constants point to, and of what was loaded from them
   for (const Variable& variable : variables)
   {
      result_types[variable.id] = variable.type;
      if (variable.storage == PUSH_CONSTANT)
         pushed[variable.id] = {};
   }
   const auto get_pointer = [&](uint32_t id) -> const Type* {
      const auto it = result_types.find(id);
      return it != result_types.end() ? GetType(it->second, TYPE_POINTER) : nullptr;
   };
   for (size_t at = function.begin; at < function.end;)
   {
      const Instruction instruction = *Spirv::ReadInstruction(words, at);
      at = instruction.GetEnd();
      const std::span<const uint32_t> operands = instruction.operands;
      if (instruction.op == FUNCTION)
      {
         // The copies' pointers may have another storage class, which would be another function type
         const Type* type = GetType(operands[3], TYPE_FUNCTION);
         for (const uint32_t parameter : type ? type->operands : std::span<const uint32_t>())
         {
            const Type* pointer = GetType(parameter, TYPE_POINTER);
            if (pointer && pointer->operands[0] != FUNCTION_CLASS && pointer->operands[0] != PRIVATE && pointer->operands[0] != UNIFORM_CONSTANT)
               return Refuse("a function with a pointer to a buffer, an input or an output");
         }
         continue;
      }
      if (IsDebug(instruction.op) || instruction.op == FUNCTION_END)
         continue;
      if ((instruction.op >= 228 && instruction.op <= 242) || instruction.op == 99)
         return Refuse("it writes to memory, which would happen twice");
      if (instruction.op >= 4400 && instruction.op <= 4500 && !GetOperands(instruction.op).known)
         return Refuse(std::format("the instruction {} (untyped pointers or groups)", instruction.op));
      const Operands known = GetOperands(instruction.op);
      if (!known.known || (known.ids != SIZE_MAX && operands.size() < known.ids) || (known.result != SIZE_MAX && operands.size() <= known.result))
         return Refuse(std::format("the instruction {}", instruction.op));
      used.insert(operands.begin(), operands.begin() + std::min(known.ids, operands.size()));
      if (known.masked)
         used.insert(operands.begin() + std::min(known.ids + 1, operands.size()), operands.end());
      if (known.result == 1)
      {
         result_types[operands[1]] = operands[0];
         const Type* pointer = GetType(operands[0], TYPE_POINTER);
         const bool is_chain = instruction.op == ACCESS_CHAIN || instruction.op == IN_BOUNDS_ACCESS_CHAIN;
         if (operands.size() > 2 && (is_chain || instruction.op == LOAD || instruction.op == BITCAST || instruction.op == CONVERT_TO_POINTER || instruction.op == COPY_OBJECT))
         {
            const Type* from = get_pointer(operands[2]);
            const auto base = pushed.find(operands[2]);
            const std::optional<Place> member = is_chain && from ? FindMember(from->operands[1], operands.subspan(3)) : Place();
            if (base != pushed.end() && member && (!is_chain || (from && from->operands[0] == PUSH_CONSTANT)))
            {
               const Place place = {base->second.offset + member->offset, is_chain ? member->matrix : base->second.matrix};
               pushed.emplace(operands[1], place);
               if (instruction.op == LOAD && from && from->operands[0] == PUSH_CONSTANT)
                  AddPushedFloats(operands[0], place);
            }
         }
         if (pointer && pointer->operands[0] == PHYSICAL_STORAGE_BUFFER)
         {
            const Type* base = is_chain && operands.size() > 2 ? get_pointer(operands[2]) : nullptr;
            if (base && base->operands[0] == PHYSICAL_STORAGE_BUFFER)
               continue; // Into what one that was found points to
            const auto address = pushed.find(operands[1]);
            if (is_chain || address == pushed.end())
               return Refuse("it reads a buffer by an address that isn't one of its push constants");
            const uint32_t size = GetSize(pointer->operands[1]).value_or(0);
            const auto known_address = std::ranges::find(result.addresses, address->second.offset, &SpirvMotionVectors::Address::push_offset);
            if (known_address == result.addresses.end())
               result.addresses.push_back({address->second.offset, size});
            else
               known_address->size = size == 0 || known_address->size == 0 ? 0 : std::max(size, known_address->size);
            continue;
         }
         // Private copies of these exist in the copied function only as what an access chain or a variable is
         if (pointer && pointer->operands[0] != FUNCTION_CLASS && pointer->operands[0] != UNIFORM_CONSTANT && !is_chain && instruction.op != FUNCTION_PARAMETER)
            return Refuse("it calculates pointers");
      }
      if (instruction.op == STORE || instruction.op == COPY_MEMORY || instruction.op == COPY_MEMORY_SIZED)
      {
         const Type* pointer = get_pointer(operands[0]);
         if (!pointer || (pointer->operands[0] != FUNCTION_CLASS && pointer->operands[0] != PRIVATE && pointer->operands[0] != OUTPUT))
            return Refuse("it writes to memory, which would happen twice");
      }
      if (instruction.op == LOAD || instruction.op == STORE || instruction.op == COPY_MEMORY || instruction.op == COPY_MEMORY_SIZED)
      {
         for (const uint32_t id : operands.subspan(instruction.op == LOAD ? 2 : 0, instruction.op == LOAD ? 1 : instruction.op == STORE ? 1
                                                                                                                                        : 2))
         {
            const Type* pointer = get_pointer(id);
            if (pointer && GetType(pointer->operands[1], TYPE_STRUCT) &&
               (pointer->operands[0] == OUTPUT || (pointer->operands[0] == PUSH_CONSTANT && version < VERSION_1_3 && GetDecoration(pointer->operands[1], BLOCK))))
               return Refuse("it copies a whole block");
         }
      }
      if (instruction.op == SWITCH)
      {
         const auto selector = result_types.find(operands[0]);
         const Type* integer = selector != result_types.end() ? GetType(selector->second, TYPE_INT) : nullptr;
         if (!integer || integer->operands[0] > 32)
            return Refuse("a switch of 64 bits");
      }
   }
   return {};
}

// With new ids for all it defines. `shared`: the ones outside of it that change, `pointers`: the types.
std::expected<Words, std::string> Patcher::CopyFunction(const Function& function, const Ids& shared, const Ids& pointers, uint32_t id)
{
   Ids own;
   std::vector<Instruction> instructions;
   for (size_t at = function.begin; at < function.end;)
   {
      const Instruction instruction = *Spirv::ReadInstruction(words, at);
      at = instruction.GetEnd();
      if (IsDebug(instruction.op) || (instruction.op == EXT_INST && debug_sets.contains(instruction.operands[2])))
         continue;
      const size_t result_id = GetOperands(instruction.op).result;
      if (result_id != SIZE_MAX)
         own[instruction.operands[result_id]] = bound++;
      instructions.push_back(instruction);
   }
   const auto map = [&](uint32_t old) {
      for (const Ids* ids : {&std::as_const(own), &shared, &pointers})
      {
         if (const auto it = ids->find(old); it != ids->end())
            return it->second;
      }
      return old;
   };
   Words copy;
   for (const Instruction& instruction : instructions)
   {
      const size_t begin = copy.size();
      copy.insert(copy.end(), words.begin() + instruction.begin, words.begin() + instruction.GetEnd());
      const std::span<uint32_t> operands = std::span(copy).subspan(begin + 1);
      if (instruction.op == FUNCTION)
      {
         operands[1] = id;
         continue;
      }
      if (instruction.op == FUNCTION_END)
         continue;
      const Operands known = GetOperands(instruction.op);
      for (size_t i = 0; i < operands.size(); i++)
      {
         const bool is_id = i < known.ids || (known.masked && i > known.ids) || (instruction.op == SWITCH && i % 2 == 1);
         if (is_id)
            operands[i] = map(operands[i]);
      }
   }
   // Without them the optimizer may calculate another position than the first run's
   for (const auto& [old, copied] : own)
   {
      const auto decorated = decorations.find(old);
      if (decorated == decorations.end())
         continue;
      for (const Instruction& instruction : decorated->second)
         Append(annotations, instruction.op, {copied}, instruction.operands.subspan(1));
   }
   return copy;
}

std::expected<void, std::string> Patcher::Patch()
{
   if (const auto parsed = Parse(); !parsed)
      return parsed;
   for (const uint32_t function : reachable)
   {
      if (const auto checked = CheckFunction(functions[function]); !checked)
         return checked;
   }
   const Type* entry_type = GetType(words[functions[entry_function].begin + 4], TYPE_FUNCTION);
   if (!entry_type || entry_type->operands.size() != 1 || !GetType(entry_type->operands[0], TYPE_VOID))
      return Refuse("an entry point with parameters");

   const uint32_t scalar = AddType(TYPE_FLOAT, {32});
   const uint32_t vector4 = AddType(TYPE_VECTOR, {scalar, 4}), vector3 = AddType(TYPE_VECTOR, {scalar, 3});
   const uint32_t integer = AddType(TYPE_INT, {32, 1}), boolean = AddType(TYPE_BOOL, {});

   // The parameters: four rows, the scale, then what tells the runs apart
   const uint32_t parameters_type = bound++, integer4 = AddType(TYPE_VECTOR, {integer, 4});
   Append(declarations, TYPE_STRUCT, {parameters_type, vector4, vector4, vector4, vector4, vector4, integer4});
   Append(annotations, DECORATE, {parameters_type, BLOCK});
   for (uint32_t i = 0; i < 6; i++)
      Append(annotations, MEMBER_DECORATE, {parameters_type, i, Spirv::OFFSET, i * 16});
   const uint32_t parameters = AddVariable(AddType(TYPE_POINTER, {UNIFORM, parameters_type}), UNIFORM);
   const auto bind = [&](uint32_t variable, uint32_t binding) {
      Append(annotations, DECORATE, {variable, Spirv::DESCRIPTOR_SET, options.set});
      Append(annotations, DECORATE, {variable, Spirv::BINDING, binding});
   };
   bind(parameters, MotionVectorBindings::PARAMETERS);

   // Both runs write private variables: what the module writes is the wrapper's. The second one reads such ones too, with other content.
   std::array<Ids, 2> pointers, shared;
   for (const auto& [id, type] : types)
   {
      if (type.op != TYPE_POINTER || type.operands[0] != OUTPUT)
         continue;
      const uint32_t pointer = AddType(TYPE_POINTER, {PRIVATE, GetPlainType(type.operands[1])});
      pointers[0][id] = pointer;
      pointers[1][id] = pointer;
   }
   const uint32_t push_class = version >= VERSION_1_3 ? STORAGE_BUFFER : UNIFORM;
   std::unordered_map<uint32_t, uint32_t> push_blocks; // The structs that are read as a buffer in the old way
   for (const auto& [id, type] : types)
   {
      if (type.op != TYPE_POINTER)
         continue;
      if (type.operands[0] == INPUT)
         pointers[1][id] = AddType(TYPE_POINTER, {PRIVATE, type.operands[1]});
      if (type.operands[0] != PUSH_CONSTANT)
         continue;
      uint32_t content = type.operands[1];
      if (version < VERSION_1_3 && GetDecoration(content, BLOCK))
      {
         const uint32_t block = bound++;
         Append(declarations, TYPE_STRUCT, {block}, GetType(content, TYPE_STRUCT)->operands);
         for (const Instruction& instruction : decorations[content])
         {
            if (instruction.op == DECORATE && instruction.operands[1] == BLOCK)
               Append(annotations, DECORATE, {block, Spirv::BUFFER_BLOCK});
            else
               Append(annotations, instruction.op, {block}, instruction.operands.subspan(1));
         }
         content = block;
      }
      // Of its own even if the module has an equal one: the types of the first run stay as they are
      const uint32_t pointer = bound++;
      Append(declarations, TYPE_POINTER, {pointer, push_class, content});
      pointers[1][id] = pointer;
   }

   struct Input
   {
      uint32_t source = 0, copy = 0, type = 0;
      uint32_t delta = 0; // The parameter's component that is added, 0 for none
   };

   std::vector<Input> inputs;
   std::vector<Variable> attributes;
   uint32_t uniform_buffers = 0, storage_buffers = 0;
   uint32_t position_output = 0;
   std::optional<uint32_t> position_member;
   for (const Variable& variable : variables)
   {
      const uint32_t content = GetType(variable.type, TYPE_POINTER)->operands[1];
      const bool in_interface = std::ranges::contains(interface_ids, variable.id);
      if (variable.storage == OUTPUT)
      {
         if (!in_interface && !used.contains(variable.id))
            continue;
         if (!variable.initializer.empty() && GetType(content, TYPE_STRUCT))
            return Refuse("an output block with a value");
         const std::optional<uint32_t> built_in = GetDecoration(variable.id, Spirv::BUILT_IN);
         if (built_in == LAYER || built_in == VIEWPORT_INDEX)
            return Refuse("it chooses the layer or the viewport");
         for (Ids& ids : shared)
            ids[variable.id] = AddVariable(pointers[0].at(variable.type), PRIVATE, variable.initializer);
         if (built_in == POSITION)
            position_output = variable.id;
         else if (HasBuiltIns(content))
         {
            for (const Instruction& instruction : decorations[content])
            {
               if (instruction.op != MEMBER_DECORATE || instruction.operands[2] != Spirv::BUILT_IN || instruction.operands.size() < 4)
                  continue;
               if (instruction.operands[3] == LAYER || instruction.operands[3] == VIEWPORT_INDEX)
                  return Refuse("it chooses the layer or the viewport");
               if (instruction.operands[3] == POSITION)
               {
                  position_output = variable.id;
                  position_member = instruction.operands[1];
               }
            }
         }
      }
      else if (!used.contains(variable.id))
         continue;
      else if (variable.storage == INPUT)
      {
         const std::optional<uint32_t> built_in = GetDecoration(variable.id, Spirv::BUILT_IN);
         if (built_in == VIEW_INDEX)
            return Refuse("it draws several views");
         const uint32_t copy = AddVariable(pointers[1].at(variable.type), PRIVATE);
         shared[1][variable.id] = copy;
         const bool is_vertex = built_in == VERTEX_INDEX || built_in == BASE_VERTEX, is_instance = built_in == INSTANCE_INDEX || built_in == BASE_INSTANCE;
         inputs.push_back({variable.id, copy, content, is_vertex ? 1u : is_instance ? 2u
                                                                                    : 0u});
         result.vertex_index |= is_vertex;
         result.instance_index |= is_instance;
         if (built_in)
            continue;
         const std::optional<uint32_t> location = GetDecoration(variable.id, Spirv::LOCATION);
         const std::expected<uint32_t, std::string> count = CountLocations(content);
         if (!location || !count)
            return Refuse(count ? "a vertex attribute without a location" : count.error());
         if (*location > 64 || *count > 64 - *location)
            return Refuse("too many vertex attributes");
         result.locations |= (*count == 64 ? ~0ull : (1ull << *count) - 1) << *location;
         attributes.push_back(variable);
      }
      else if (variable.storage == PRIVATE)
         shared[1][variable.id] = AddVariable(variable.type, PRIVATE, variable.initializer);
      else if (variable.storage == PUSH_CONSTANT)
      {
         const uint32_t copy = AddVariable(pointers[1].at(variable.type), push_class);
         shared[1][variable.id] = copy;
         bind(copy, MotionVectorBindings::PUSH_CONSTANTS);
         Append(annotations, DECORATE, {copy, Spirv::NON_WRITABLE});
         result.push_constants = true;
      }
      else if (variable.storage == UNIFORM || variable.storage == STORAGE_BUFFER)
      {
         if (!GetType(content, TYPE_STRUCT))
            return Refuse("an array of buffers");
         const bool storage = variable.storage == STORAGE_BUFFER || GetDecoration(content, Spirv::BUFFER_BLOCK).has_value();
         uint32_t& count = storage ? storage_buffers : uniform_buffers;
         if (count == MotionVectorBindings::MAX_BUFFERS)
            return Refuse(std::format("more than {} {} buffers", MotionVectorBindings::MAX_BUFFERS, storage ? "storage" : "uniform"));
         const uint32_t binding = (storage ? MotionVectorBindings::STORAGE_BUFFERS : MotionVectorBindings::UNIFORM_BUFFERS) + count++;
         const uint32_t copy = AddVariable(variable.type, variable.storage);
         shared[1][variable.id] = copy;
         const auto decorated = decorations.find(variable.id);
         for (const Instruction& instruction : decorated != decorations.end() ? decorated->second : std::vector<Instruction>())
         {
            if (instruction.operands[1] != Spirv::DESCRIPTOR_SET && instruction.operands[1] != Spirv::BINDING)
               Append(annotations, instruction.op, {copy}, instruction.operands.subspan(1));
         }
         bind(copy, binding);
         result.buffers.push_back({GetDecoration(variable.id, Spirv::DESCRIPTOR_SET).value_or(0), GetDecoration(variable.id, Spirv::BINDING).value_or(0), storage, binding});
      }
      else if (variable.storage == UNIFORM_CONSTANT)
      {
         constexpr uint32_t BUFFER_DIMENSION = 5;
         const Type* sampled = GetType(content, TYPE_SAMPLED_IMAGE);
         const Type* image = GetType(sampled ? sampled->operands[0] : content, TYPE_IMAGE);
         result.texel_buffers |= image && image->operands.size() > 1 && image->operands[1] == BUFFER_DIMENSION;
      }
      else
         return Refuse(std::format("a variable of the storage class {}", variable.storage));
   }
   if (position_output == 0)
      return Refuse("it writes no position");

   if (options.previous_vertices && result.locations != 0)
   {
      const uint32_t highest = uint32_t(std::bit_width(result.locations));
      uint32_t shift = 1;
      while (shift < 64 && (result.locations & (result.locations << shift)) != 0)
         shift++;
      if (highest + shift > std::min(options.max_locations, 64u))
         return Refuse("no free vertex attributes for the previous vertices");
      result.previous_location = shift;
      for (const Variable& variable : attributes)
      {
         const uint32_t copy = AddVariable(variable.type, INPUT);
         for (const Instruction& instruction : decorations[variable.id])
         {
            if (instruction.op == DECORATE && instruction.operands[1] == Spirv::LOCATION)
               Append(annotations, DECORATE, {copy, Spirv::LOCATION, instruction.operands[2] + shift});
            else
               Append(annotations, instruction.op, {copy}, instruction.operands.subspan(1));
         }
         std::ranges::find(inputs, variable.id, &Input::source)->source = copy;
      }
   }

   // The runs
   std::array<uint32_t, 2> runs;
   for (uint32_t run = 0; run < 2; run++)
   {
      for (const uint32_t function : reachable)
         shared[run][function] = bound++;
      runs[run] = shared[run][entry_function];
      for (const uint32_t function : reachable)
      {
         const std::expected<Words, std::string> copy = CopyFunction(functions[function], shared[run], pointers[run], shared[run][function]);
         if (!copy)
            return Error(copy.error());
         code.insert(code.end(), copy->begin(), copy->end());
      }
   }

   // The wrapper
   const uint32_t pointer_output4 = AddType(TYPE_POINTER, {OUTPUT, vector4}), pointer_output3 = AddType(TYPE_POINTER, {OUTPUT, vector3});
   const uint32_t pointer_private4 = AddType(TYPE_POINTER, {PRIVATE, vector4});
   const uint32_t pointer_row = AddType(TYPE_POINTER, {UNIFORM, vector4}), pointer_integer = AddType(TYPE_POINTER, {UNIFORM, integer});
   const uint32_t position = AddVariable(pointer_output4, OUTPUT);
   Append(annotations, DECORATE, {position, Spirv::BUILT_IN, POSITION});
   Append(annotations, DECORATE, {position, INVARIANT});
   for (const Variable& variable : variables)
   {
      if (!options.keep_outputs || variable.storage != OUTPUT || !shared[0].contains(variable.id))
         continue;
      const std::expected<uint32_t, std::string> locations_end = GetLocationsEnd(variable);
      if (!locations_end)
         return Refuse(std::format("its outputs: {}", locations_end.error()));
      result.position_location = std::max(result.position_location, *locations_end);
   }
   if (options.keep_outputs && result.position_location + 2 > options.max_output_locations)
      return Refuse("no free outputs for the positions");
   std::array<uint32_t, 2> varyings;
   for (uint32_t i = 0; i < 2; i++)
   {
      varyings[i] = AddVariable(pointer_output3, OUTPUT);
      Append(annotations, DECORATE, {varyings[i], Spirv::LOCATION, result.position_location + i});
   }
   std::array<uint32_t, 6> indices;
   for (uint32_t i = 0; i < uint32_t(indices.size()); i++)
      indices[i] = AddConstant(integer, i);
   const uint32_t member = position_member ? AddConstant(integer, *position_member) : 0;

   const auto add = [&](uint32_t op, uint32_t type, std::initializer_list<uint32_t> operands) {
      const uint32_t id = bound++;
      code.push_back(uint32_t(3 + operands.size()) << 16 | op);
      code.insert(code.end(), {type, id});
      code.insert(code.end(), operands);
      return id;
   };
   const auto load_position = [&](uint32_t run) {
      uint32_t pointer = shared[run].at(position_output);
      if (position_member)
         pointer = add(ACCESS_CHAIN, pointer_private4, {pointer, member});
      return add(LOAD, vector4, {pointer});
   };
   const auto load_parameter = [&](uint32_t component) {
      return add(LOAD, integer, {add(ACCESS_CHAIN, pointer_integer, {parameters, indices[5], indices[component]})});
   };
   const auto load_row = [&](uint32_t row) { return add(LOAD, vector4, {add(ACCESS_CHAIN, pointer_row, {parameters, indices[row]})}); };
   const uint32_t wrapper = bound++, void_type = entry_type->operands[0], function_type = words[functions[entry_function].begin + 4];
   const uint32_t start = bound++, matched = bound++, unmatched = bound++, end = bound++;
   Append(code, FUNCTION, {void_type, wrapper, 0, function_type});
   Append(code, LABEL, {start});
   add(FUNCTION_CALL, void_type, {runs[0]});
   const uint32_t current = load_position(0);
   Append(code, STORE, {position, current});
   for (const Variable& variable : variables)
   {
      if (!options.keep_outputs || variable.storage != OUTPUT || !shared[0].contains(variable.id))
         continue;
      if (const auto written = KeepOutput(variable, shared[0].at(variable.id)); !written)
         return written;
   }
   const uint32_t is_matched = add(I_NOT_EQUAL, boolean, {load_parameter(0), indices[0]});
   Append(code, SELECTION_MERGE, {end, 0});
   Append(code, BRANCH_CONDITIONAL, {is_matched, matched, unmatched});

   Append(code, LABEL, {matched});
   for (const Input& input : inputs)
   {
      uint32_t value = add(LOAD, input.type, {input.source});
      if (input.delta != 0)
         value = add(I_ADD, input.type, {value, load_parameter(input.delta)});
      Append(code, STORE, {input.copy, value});
   }
   add(FUNCTION_CALL, void_type, {runs[1]});
   const uint32_t previous = load_position(1);
   Append(code, BRANCH, {end});

   Append(code, LABEL, {unmatched});
   std::array<uint32_t, 4> reprojected;
   for (uint32_t row = 0; row < 4; row++)
      reprojected[row] = add(DOT, scalar, {load_row(row), current});
   const uint32_t moved = add(COMPOSITE_CONSTRUCT, vector4, {reprojected[0], reprojected[1], reprojected[2], reprojected[3]});
   Append(code, BRANCH, {end});

   Append(code, LABEL, {end});
   const uint32_t last = add(PHI, vector4, {previous, matched, moved, unmatched});
   const uint32_t scale4 = load_row(4);
   const uint32_t one = AddConstant(scalar, std::bit_cast<uint32_t>(1.f));
   const uint32_t scale = add(COMPOSITE_CONSTRUCT, vector3, {add(COMPOSITE_EXTRACT, scalar, {scale4, 0}), add(COMPOSITE_EXTRACT, scalar, {scale4, 1}), one});
   for (uint32_t i = 0; i < 2; i++)
   {
      const uint32_t from = i == 0 ? current : last;
      const uint32_t picked = add(79, vector3, {from, from, 0, 1, 3});
      Append(code, STORE, {varyings[i], add(F_MUL, vector3, {picked, scale})});
   }
   Append(code, RETURN, {});
   Append(code, FUNCTION_END, {});
   result.code = Assemble(wrapper);
   return {};
}

Words Patcher::Assemble(uint32_t wrapper) const
{
   Words module(words.begin(), words.begin() + HEADER_WORDS);
   module[BOUND_WORD] = bound;
   std::unordered_set<uint32_t> gone; // What only the original functions define
   for (const auto& [id, function] : functions)
   {
      for (size_t at = function.begin; at < function.end;)
      {
         const Instruction instruction = *Spirv::ReadInstruction(words, at);
         at = instruction.GetEnd();
         if (instruction.op == FUNCTION)
            gone.insert(instruction.operands[1]);
         else if (IsDebug(instruction.op) || instruction.op == FUNCTION_END)
            continue;
         else if (const Operands known = GetOperands(instruction.op); known.result != SIZE_MAX && known.result < instruction.operands.size())
            gone.insert(instruction.operands[known.result]);
         else if (!known.known && instruction.operands.size() > 1)
            gone.insert(instruction.operands[1]); // Of a function the entry point doesn't reach
      }
   }
   std::unordered_set<uint32_t> dropped; // The outputs, whose decorations could collide with the wrapper's
   for (const Variable& variable : variables)
   {
      if (variable.storage == OUTPUT && !kept.contains(variable.id))
         dropped.insert(variable.id);
   }
   bool annotated = false, entered = false;
   for (const Instruction& instruction : globals)
   {
      const auto copy = [&] { module.insert(module.end(), words.begin() + instruction.begin, words.begin() + instruction.GetEnd()); };
      const uint32_t op = instruction.op;
      if (op == EXT_INST_IMPORT && debug_sets.contains(instruction.operands[0]))
         continue;
      if (op == EXTENSION && GetString(instruction.operands) == "SPV_KHR_non_semantic_info")
         continue;
      const bool preamble = op == CAPABILITY || op == EXTENSION || op == EXT_INST_IMPORT || op == MEMORY_MODEL;
      if (!preamble && !entered)
      {
         entered = true;
         Words operands = {VERTEX, wrapper};
         operands.append_range(MakeString(options.entry_point));
         for (const uint32_t id : interface_ids)
         {
            if (!dropped.contains(id))
               operands.push_back(id);
         }
         operands.append_range(added_interface);
         Append(module, ENTRY_POINT, {}, operands);
      }
      if (op == EXECUTION_MODE || op == EXECUTION_MODE_ID)
      {
         if (instruction.operands[0] != entry_function)
            continue;
         copy();
         module[module.size() - instruction.operands.size()] = wrapper;
         continue;
      }
      const bool decoration = op == DECORATE || op == DECORATE_ID || op == DECORATE_STRING || op == MEMBER_DECORATE || op == MEMBER_DECORATE_STRING;
      if (decoration && (gone.contains(instruction.operands[0]) || dropped.contains(instruction.operands[0])))
         continue;
      if (!preamble && !decoration && !annotated)
      {
         annotated = true;
         module.insert(module.end(), annotations.begin(), annotations.end());
      }
      if (op == VARIABLE && dropped.contains(instruction.operands[1]))
         continue;
      copy();
   }
   module.insert(module.end(), declarations.begin(), declarations.end());
   module.insert(module.end(), code.begin(), code.end());
   return module;
}
} // namespace

std::expected<SpirvMotionVectors, std::string> AddSpirvMotionVectors(std::span<const uint32_t> words, const SpirvMotionVectorOptions& options)
{
   Patcher patcher = {.words = words, .options = options};
   if (const auto patched = patcher.Patch(); !patched)
      return std::unexpected(patched.error());
   return std::move(patcher.result);
}

std::vector<uint32_t> MakeSpirvMotionVectorPixelShader()
{
   enum Id : uint32_t
   {
      MAIN = 1,
      VOID_TYPE,
      MAIN_TYPE,
      SCALAR,
      VECTOR2,
      VECTOR3,
      POINTER_INPUT,
      POINTER_OUTPUT,
      CURRENT,
      LAST,
      TARGET,
      START,
      FIRST_FREE,
   };

   constexpr uint32_t SHADER = 1, ORIGIN_UPPER_LEFT = 7;
   Words module = {Spirv::MAGIC, 0x10000, 0, 0, 0};
   Append(module, CAPABILITY, {SHADER});
   Append(module, MEMORY_MODEL, {0, 1}); // Logical, GLSL450
   Words entry = {FRAGMENT, MAIN};
   entry.append_range(MakeString("main"));
   entry.insert(entry.end(), {CURRENT, LAST, TARGET});
   Append(module, ENTRY_POINT, {}, entry);
   Append(module, EXECUTION_MODE, {MAIN, ORIGIN_UPPER_LEFT});
   Append(module, DECORATE, {CURRENT, Spirv::LOCATION, 0});
   Append(module, DECORATE, {LAST, Spirv::LOCATION, 1});
   Append(module, DECORATE, {TARGET, Spirv::LOCATION, 0});
   Append(module, TYPE_VOID, {VOID_TYPE});
   Append(module, TYPE_FUNCTION, {MAIN_TYPE, VOID_TYPE});
   Append(module, TYPE_FLOAT, {SCALAR, 32});
   Append(module, TYPE_VECTOR, {VECTOR2, SCALAR, 2});
   Append(module, TYPE_VECTOR, {VECTOR3, SCALAR, 3});
   Append(module, TYPE_POINTER, {POINTER_INPUT, INPUT, VECTOR3});
   Append(module, TYPE_POINTER, {POINTER_OUTPUT, OUTPUT, VECTOR2});
   Append(module, VARIABLE, {POINTER_INPUT, CURRENT, INPUT});
   Append(module, VARIABLE, {POINTER_INPUT, LAST, INPUT});
   Append(module, VARIABLE, {POINTER_OUTPUT, TARGET, OUTPUT});
   Append(module, FUNCTION, {VOID_TYPE, MAIN, 0, MAIN_TYPE});
   Append(module, LABEL, {START});
   uint32_t next = FIRST_FREE;
   const auto project = [&](uint32_t variable) {
      const uint32_t value = next, position = next + 1, w = next + 2, divisor = next + 3, projected = next + 4;
      next += 5;
      Append(module, LOAD, {VECTOR3, value, variable});
      Append(module, 79, {VECTOR2, position, value, value, 0, 1});
      Append(module, COMPOSITE_EXTRACT, {SCALAR, w, value, 2});
      Append(module, COMPOSITE_CONSTRUCT, {VECTOR2, divisor, w, w});
      Append(module, F_DIV, {VECTOR2, projected, position, divisor});
      return projected;
   };
   const uint32_t current = project(CURRENT), last = project(LAST), motion = next++;
   Append(module, F_SUB, {VECTOR2, motion, last, current});
   Append(module, STORE, {TARGET, motion});
   Append(module, RETURN, {});
   Append(module, FUNCTION_END, {});
   module[BOUND_WORD] = next;
   return module;
}

std::optional<std::vector<uint32_t>> MakeSpirvPositionInvariant(std::span<const uint32_t> words)
{
   if (words.size() <= HEADER_WORDS || words[0] != Spirv::MAGIC)
      return std::nullopt;
   bool vertex = false;
   std::vector<Instruction> positions;
   std::vector<std::pair<uint32_t, uint32_t>> invariant; // Targets, with the member
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = Spirv::ReadInstruction(words, at);
      if (!instruction)
         return std::nullopt;
      at = instruction->GetEnd();
      const std::span<const uint32_t> operands = instruction->operands;
      if (instruction->op == FUNCTION)
         break;
      if (instruction->op == ENTRY_POINT && !operands.empty())
         vertex |= operands[0] == VERTEX;
      const size_t member = instruction->op == MEMBER_DECORATE ? 1 : 0;
      if ((instruction->op != DECORATE && !member) || operands.size() < 2 + member)
         continue;
      if (operands[1 + member] == INVARIANT)
         invariant.push_back({operands[0], member ? operands[1] : UINT32_MAX});
      else if (operands[1 + member] == Spirv::BUILT_IN && operands.size() > 2 + member && operands[2 + member] == POSITION)
         positions.push_back(*instruction);
   }
   if (!vertex)
      return std::nullopt;
   std::erase_if(positions, [&](const Instruction& position) {
      return std::ranges::contains(invariant, std::pair(position.operands[0], position.op == MEMBER_DECORATE ? position.operands[1] : UINT32_MAX));
   });
   if (positions.empty())
      return std::nullopt;
   Words patched;
   patched.reserve(words.size() + positions.size() * 4);
   size_t copied = 0;
   for (const Instruction& position : positions)
   {
      patched.insert(patched.end(), words.begin() + copied, words.begin() + position.GetEnd());
      copied = position.GetEnd();
      if (position.op == MEMBER_DECORATE)
         Append(patched, MEMBER_DECORATE, {position.operands[0], position.operands[1], INVARIANT});
      else
         Append(patched, DECORATE, {position.operands[0], INVARIANT});
   }
   patched.insert(patched.end(), words.begin() + copied, words.end());
   return patched;
}
} // namespace Patching
} // namespace Shaders
} // namespace Luma
