// Which of Youngblood's shaders ScaledShaders.hpp changes, of all sets, and SceneShaders.hpp against what they write. Writes the changed ones for the
// validator. Built and run by Check.py.
// Usage: ShaderCheck.exe <folder of "<hash>.<stage>.spv"> <folder for the changed ones>. Exit code: the failures.
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ScaledShaders.hpp"

// The engine's debug views and its editor's: the game never draws them
constexpr uint32_t DEBUG_SHADERS[] = {0x25971D9E, 0x2631F80B, 0x2DB11DF6, 0x5EC5BB4A, 0x6CC849B0, 0x83BBB1CB, 0x83EE1796, 0x94C6D3D8, 0xC8719D8B, 0xFAA2F04A};

struct Outputs
{
   std::unordered_map<uint32_t, uint32_t> locations; // To variables
   bool copies_color = false; // Output 1 gets what is in output 0
};

Outputs GetOutputs(const std::vector<uint32_t>& words)
{
   using namespace Luma::Shaders::Spirv;
   constexpr uint32_t STORAGE_OUTPUT = 3;
   std::unordered_map<uint32_t, uint32_t> locations; // By variable
   std::unordered_set<uint32_t> colors; // What comes from output 0
   Outputs outputs;
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const auto instruction = ReadInstruction(words, at);
      if (!instruction)
         break;
      at = instruction->GetEnd();
      const auto operands = instruction->operands;
      const auto get = [&outputs](uint32_t location) {
         const auto it = outputs.locations.find(location);
         return it != outputs.locations.end() ? it->second : 0;
      };
      if (instruction->op == OP_DECORATE && operands.size() == 3 && operands[1] == LOCATION)
         locations[operands[0]] = operands[2];
      else if (instruction->op == OP_VARIABLE && operands[2] == STORAGE_OUTPUT && locations.contains(operands[1]))
         outputs.locations[locations[operands[1]]] = operands[1];
      else if (instruction->op == OP_LOAD && get(0) != 0 && operands[2] == get(0))
         colors.insert(operands[1]);
      else if (instruction->op == OP_VECTOR_SHUFFLE && (colors.contains(operands[2]) || colors.contains(operands[3])))
         colors.insert(operands[1]);
      else if (instruction->op == OP_STORE && get(1) != 0 && operands[0] == get(1))
         outputs.copies_color |= colors.contains(operands[1]);
   }
   return outputs;
}

size_t CountInstructions(const std::vector<uint32_t>& words, uint32_t op)
{
   using namespace Luma::Shaders::Spirv;
   size_t count = 0;
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const auto instruction = ReadInstruction(words, at);
      if (!instruction)
         break;
      at = instruction->GetEnd();
      count += instruction->op == op;
   }
   return count;
}

int wmain(int count, wchar_t** arguments)
{
   if (count != 3)
      return 1;
   int failures = 0;
   const auto check = [&failures](const char* name, bool passed) {
      std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
      failures += !passed;
   };
   const auto has = [](const std::vector<uint32_t>& words, float value) { return std::ranges::contains(words, std::bit_cast<uint32_t>(value)); };
   size_t shaders = 0, grids = 0, highlights = 0, missed = 0, scene = 0, wrong_outputs = 0, spectres = 0;
   std::set<uint32_t> by_hash; // Of the passes known by it
   for (const auto& entry : std::filesystem::directory_iterator(arguments[1]))
   {
      const std::string name = entry.path().filename().string();
      if (!name.ends_with(".ps.spv"))
         continue;
      std::ifstream file(entry.path(), std::ios::binary);
      const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
      std::copy_n(bytes.data(), words.size() * sizeof(uint32_t), reinterpret_cast<char*>(words.data()));
      const auto hash = uint32_t(std::strtoul(name.c_str(), nullptr, 16));
      shaders++;
      if (const uint32_t mask = Youngblood::GetSceneOutputs(hash))
      {
         const Outputs outputs = GetOutputs(words);
         scene++;
         if (!outputs.locations.contains(0) || mask != (outputs.copies_color ? 0b11u : 0b1u))
         {
            std::printf("     %s: the mask of its scene outputs is %u\n", name.c_str(), mask);
            wrong_outputs++;
         }
      }
      if (std::ranges::contains(DEBUG_SHADERS, hash))
         continue;
      const auto patched = Youngblood::PatchScaledShader(words, hash);
      const bool has_grid = has(words, 160.f) && has(words, 90.f);
      if (Youngblood::MayCountPixels(hash) && has_grid && !patched)
      {
         std::printf("     %s has the grid and isn't changed\n", name.c_str());
         missed++;
      }
      if (!patched)
         continue;
      if (!Youngblood::MayCountPixels(hash))
      {
         std::printf("     %s would change, but isn't known\n", name.c_str());
         missed++;
         continue;
      }
      if (std::ranges::contains(Youngblood::SPECTRES, hash))
      {
         // The pattern's factor, and for each of the two sums of the last frame's position its factor, offset and scale
         using namespace Luma::Shaders::Spirv;
         by_hash.insert(hash);
         spectres += CountInstructions(*patched, OP_F_DIV) == CountInstructions(words, OP_F_DIV) + 1 + 2 * 3;
      }
      else if (std::ranges::contains(Youngblood::WATER_DEPTH_READERS, hash) || std::ranges::contains(Youngblood::RAINDROPS, hash))
         by_hash.insert(hash);
      else if (has_grid)
         grids++;
      else
         highlights++;
      std::ofstream(std::filesystem::path(arguments[2]) / entry.path().filename(), std::ios::binary).write(reinterpret_cast<const char*>(patched->data()), std::streamsize(patched->size() * sizeof(uint32_t)));
      words.back() += 1 << 16; // An instruction longer than what is left
      missed += Youngblood::PatchScaledShader(words, hash).has_value(); // Cut short
   }
   std::printf("     %zu pixel shaders, %zu to the scene: %zu with the texture grid, %zu with the highlight, %zu by their hash\n", shaders, scene, grids, highlights, by_hash.size());
   check("the grid of 72 materials, no highlight, the depth of field's 3, the raindrops' 2 and the spectre's 4", grids == 72 && highlights == 0 && by_hash.size() == Youngblood::WATER_DEPTH_READERS.size() + Youngblood::RAINDROPS.size() + Youngblood::SPECTRES.size());
   check("the spectre's pattern and both sums of its last frame's position", spectres == Youngblood::SPECTRES.size());
   check("none missed, none that Luma doesn't patch, and none cut short", missed == 0);
   check("the scene's shaders are all there, and output 1 is a color where the list says so", scene == Youngblood::SCENE_SHADERS.size() && wrong_outputs == 0);
   return failures;
}
