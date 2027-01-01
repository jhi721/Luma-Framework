// RayPatch.hpp on the game's four ray generation shaders of the reflections, as they are and after Core's upgrade of their images. Writes them for Check.py, which builds and runs this.
// Usage: RayPatchCheck.exe <folder of "<hash>.rgen.spv"> <folder for the changed ones>. Exit code: the failures.
#define _MSVC_STL_HARDENING 1 // A read outside of a span ends the program

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <vector>

#include "RayPatch.hpp"
#include "Shaders/ShaderSpirv.hpp"

using Words = std::vector<uint32_t>;
using Luma::Shaders::Spirv::Instruction;

constexpr uint32_t R11F_G11F_B10F = 8; // A SpvImageFormat

Words ReadWords(const std::filesystem::path& path)
{
   std::ifstream file(path, std::ios::binary);
   const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   Words words(bytes.size() / sizeof(uint32_t));
   std::copy_n(bytes.data(), words.size() * sizeof(uint32_t), reinterpret_cast<char*>(words.data()));
   return words;
}

template <typename T>
void Write(const std::filesystem::path& path, const std::vector<T>& values)
{
   std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(values.data()), std::streamsize(values.size() * sizeof(T)));
}

// Whether the patch refuses the module with one instruction damaged, each of those that it looks for: `word` of it changed, or for 0 the instruction twice.
// `count`: how many there are.
template <typename IsWanted>
bool Refuses(const Words& words, uint32_t hash, size_t count, size_t word, IsWanted&& is_wanted)
{
   using namespace Luma::Shaders::Spirv;
   size_t tried = 0, refused = 0;
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const std::optional<Instruction> instruction = ReadInstruction(words, at);
      if (!instruction)
         return false;
      at = instruction->GetEnd();
      if (!is_wanted(*instruction))
         continue;
      Words changed = words;
      if (word != 0)
         changed[instruction->begin + word] ^= 1;
      else
         changed.insert(changed.begin() + at, words.begin() + instruction->begin, words.begin() + at);
      tried++;
      refused += !DoomEternal::PatchRays(hash, changed);
   }
   if (tried != count || refused != tried)
      std::printf("     %08X: %zu damaged at word %zu, %zu expected, %zu refused\n", hash, tried, word, count, refused);
   return tried == count && refused == tried;
}

bool RefusesDamaged(const Words& words, uint32_t hash, bool has_distance)
{
   using namespace Luma::Shaders::Spirv;
   using namespace DoomEternal::Rays;
   const auto is_constant = [](float value) { return [value](const Instruction& i) { return i.op == OP_CONSTANT && i.operands[2] == std::bit_cast<uint32_t>(value); }; };
   const auto is_decoration = [](uint32_t decoration, uint32_t value) { return [=](const Instruction& i) { return i.op == OP_DECORATE && i.operands.size() == 3 && i.operands[1] == decoration && i.operands[2] == value; }; };
   const auto is_offset = [](uint32_t member, uint32_t offset) { return [=](const Instruction& i) { return i.op == OP_MEMBER_DECORATE && i.operands.size() == 4 && i.operands[1] == member && i.operands[3] == offset; }; };
   const auto is_trace = [](const Instruction& i) { return i.op == OP_TRACE_RAY; };
   const auto get_id = [&](uint32_t bits) { // Of a constant
      uint32_t id = 0;
      for (size_t at = HEADER_WORDS; at < words.size();)
      {
         const Instruction instruction = *ReadInstruction(words, at);
         at = instruction.GetEnd();
         if (instruction.op == OP_CONSTANT && instruction.operands[2] == bits)
            id = instruction.operands[1];
      }
      return id;
   };
   const auto is_library = [](const Instruction& i) { return i.op == OP_EXT_INST_IMPORT && GetString(i.operands.subspan(1)) == "GLSL.std.450"; };
   const uint32_t game_offset = get_id(std::bit_cast<uint32_t>(0.001f));
   const auto is_division = [=](const Instruction& i) { return i.op == OP_F_DIV && i.operands[2] == game_offset; };
   bool passed = Refuses(words, hash, 1, 2, is_library) && Refuses(words, hash, 1, 3, is_constant(0.001f)) && Refuses(words, hash, 1, 3, is_constant(0.5f)) &&
      Refuses(words, hash, 1, 4, is_offset(LOD_BIAS_MEMBER, LOD_BIAS_OFFSET)) && Refuses(words, hash, 1, 0, is_division);
   if (has_distance)
   {
      passed = passed && Refuses(words, hash, 1, 3, is_decoration(BINDING, COMPOSITE_BINDING)) && Refuses(words, hash, 2, 0, is_trace);
   }
   return passed;
}

// Reads outside of a broken module end the program
void PatchBroken(const Words& words, uint32_t hash)
{
   for (size_t i = 0; i < words.size(); i++)
   {
      Words changed = words;
      for (const uint32_t mask : {1u, 0x10000u, 0xFFFFFFFFu})
      {
         changed[i] = words[i] ^ mask;
         (void)DoomEternal::PatchRays(hash, changed);
      }
   }
   for (size_t size = 0; size < words.size(); size += 7)
      (void)DoomEternal::PatchRays(hash, std::span(words).first(size));
}

int wmain(int count, wchar_t** arguments)
{
   if (count != 3)
      return 1;
   const std::filesystem::path folder = arguments[1], output = arguments[2];
   int failures = 0;
   const auto check = [&failures](const char* name, bool passed) {
      std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
      failures += !passed;
   };
   size_t patched = 0, refused = 0;
   for (const bool has_distance : {true, false})
   {
      const auto& hashes = has_distance ? DoomEternal::FULL_RAY_SHADERS : DoomEternal::SCALED_RAY_SHADERS;
      const auto& others = has_distance ? DoomEternal::SCALED_RAY_SHADERS : DoomEternal::FULL_RAY_SHADERS;
      for (const uint32_t hash : hashes)
      {
         const Words game = ReadWords(folder / std::format("{:08X}.rgen.spv", hash));
         const auto upgraded = Luma::Shaders::Spirv::RemoveStorageFormats(game, std::array{R11F_G11F_B10F}, true);
         if (!Luma::Shaders::Spirv::IsRayTracing(game) || !upgraded || upgraded->empty())
            continue;
         Write(output / std::format("{:08X}.core.spv", hash), *upgraded);
         size_t modules = 0;
         bool refuses = true;
         for (const auto& [name, module] : {std::pair("rays", &game), std::pair("core-rays", &*upgraded)})
         {
            const std::optional<Words> changed = DoomEternal::PatchRays(hash, *module);
            if (!changed)
               continue;
            Write(output / std::format("{:08X}.{}.spv", hash, name), *changed);
            modules++;
            Words cut = *module;
            cut.back() += 1 << 16;
            // Another shader's hash, the other pair's, twice, cut short, empty, and without what it looks for
            refuses = refuses && !DoomEternal::PatchRays(hash ^ 1, *module) && (has_distance || !DoomEternal::PatchRays(others[0], *module)) && !DoomEternal::PatchRays(hash, *changed) &&
               !DoomEternal::PatchRays(hash, cut) && !DoomEternal::PatchRays(hash, {}) && RefusesDamaged(*module, hash, has_distance);
         }
         if (hash == hashes[0])
            PatchBroken(game, hash);
         patched += modules == 2;
         refused += refuses;
      }
   }
   check("all four are patched, as they are and after Core's upgrade", patched == 4);
   check("none that isn't as expected, and none twice", refused == 4);

   std::vector<float> marks; // The player's bias, the changes, the marked one
   for (const float bias : {0.f, -0.33f, -5.f, 0.5f, 1.f, -0.0625f, -1.03125f, 2.7f, -0.001f, -16.f, 100.3f, 0.01f, -2.999f})
   {
      for (uint32_t changes = 0; changes < DoomEternal::RAY_CHANGES_END; changes++)
         marks.insert(marks.end(), {bias, float(changes), DoomEternal::MarkRays(bias, changes)});
   }
   Write(output / "marks.bin", marks);
   return failures;
}
