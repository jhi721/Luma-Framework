// Which of Wolfenstein II's shaders ScaledShaders.hpp changes, of all four sets. Writes them for the validator. Built and run by Check.py.
// Usage: ShaderCheck.exe <folder of "<hash>.<stage>.spv"> <folder for the changed ones>. Exit code: the failures.
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "ScaledShaders.hpp"

// The engine's debug views and its editor's: the game never draws them
constexpr uint32_t DEBUG_SHADERS[] = {0x266311DF, 0x53C92BFB, 0x86F7051E, 0xB3B787CC, 0xD9755635, 0xFA417CE6};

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
   size_t shaders = 0, grids = 0, highlights = 0, missed = 0;
   std::vector<uint32_t> by_hash; // Of the passes known by it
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
      if (std::ranges::contains(DEBUG_SHADERS, hash))
         continue;
      const auto patched = Wolfenstein2::PatchScaledShader(words, hash);
      const bool has_grid = has(words, 160.f) && has(words, 90.f);
      if (Wolfenstein2::MayCountPixels(hash) && has_grid && !patched)
      {
         std::printf("     %s has the grid and isn't changed\n", name.c_str());
         missed++;
      }
      if (!patched)
         continue;
      if (!Wolfenstein2::MayCountPixels(hash))
      {
         std::printf("     %s would change, but isn't known\n", name.c_str());
         missed++;
         continue;
      }
      if (std::ranges::contains(Wolfenstein2::WATER_DEPTH_READERS, hash) || std::ranges::contains(Wolfenstein2::LASER_RETICLES, hash))
         by_hash.push_back(hash);
      else if (has_grid)
         grids++;
      else
         highlights++;
      std::ofstream(std::filesystem::path(arguments[2]) / entry.path().filename(), std::ios::binary).write(reinterpret_cast<const char*>(patched->data()), std::streamsize(patched->size() * sizeof(uint32_t)));
      words.back() += 1 << 16; // An instruction longer than what is left
      missed += Wolfenstein2::PatchScaledShader(words, hash).has_value(); // Cut short
   }
   std::printf("     %zu pixel shaders: %zu with the texture grid, %zu with the highlight, %zu by their hash\n", shaders, grids, highlights, by_hash.size());
   check("the grid of 54 materials, the highlight of 106, the depth of field's 6 and the reticle's 4", grids == 54 && highlights == 106 && by_hash.size() == Wolfenstein2::WATER_DEPTH_READERS.size() + Wolfenstein2::LASER_RETICLES.size());
   check("none missed, none that Luma doesn't patch, and none cut short", missed == 0);
   return failures;
}
