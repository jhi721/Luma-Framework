// Which of Youngblood's shaders ScaledShaders.hpp, AlbedoPatch.hpp, RayJitterPatch.hpp, RayHitPatch.hpp and GlassPatch.hpp change, of all sets, and SceneShaders.hpp against what they write. Writes the
// changed ones for the validator. Built and run by Check.py.
// Usage: ShaderCheck.exe <folder of "<hash>.<stage>.spv"> <folder for the changed ones>. Exit code: the failures.
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AlbedoPatch.hpp"
#include "GlassPatch.hpp"
#include "RayHitPatch.hpp"
#include "RayJitterPatch.hpp"
#include "ScaledShaders.hpp"
#include "Shaders/ShaderOutputClampSpirv.hpp"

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

// The original with a load of the struct's first member, its root and its components before the last target's vector, and nothing else
bool OnlyAddsAlbedo(const std::vector<uint32_t>& words, const std::vector<uint32_t>& patched)
{
   using namespace Luma::Shaders::Spirv;
   constexpr size_t ADDED = 5 + 4 + 6 + 3 * 5;
   if (patched.size() != words.size() + ADDED || patched[BOUND_WORD] != words[BOUND_WORD] + 6)
      return false;
   std::vector<uint32_t> restored = patched;
   restored[BOUND_WORD] = words[BOUND_WORD];
   const size_t begin = size_t(std::ranges::mismatch(words, restored).in1 - words.begin());
   // The vector's first word can be equal to the added code's
   for (size_t at = begin - std::min(begin, size_t(2)); at <= begin && at + ADDED + 6 < restored.size(); at++)
   {
      std::vector<uint32_t> candidate = restored;
      candidate.erase(candidate.begin() + at, candidate.begin() + at + ADDED);
      const auto vector = ReadInstruction(candidate, at);
      if (!vector || vector->op != OP_COMPOSITE_CONSTRUCT || vector->operands.size() != 6)
         continue;
      std::copy_n(words.begin() + at + 3, 3, candidate.begin() + at + 3); // Its rgb
      if (candidate == words)
         return true;
   }
   return false;
}

// Modules that aren't as the albedo's patch expects: cut short, without one of the two outputs or the math functions, with another black or another index of
// the struct's members
bool RefusesOthers(const std::vector<uint32_t>& words, uint32_t hash)
{
   using namespace Luma::Shaders::Spirv;
   const std::unordered_map<uint32_t, uint32_t> outputs = GetOutputs(words).locations;
   size_t accepted = 0, refused_constants = 0;
   const auto try_module = [&](const std::vector<uint32_t>& module) { accepted += Youngblood::PatchAlbedo(module, hash).has_value(); };
   std::vector<uint32_t> cut = words;
   cut.back() += 1 << 16;
   try_module(cut);
   try_module({words.begin(), words.begin() + HEADER_WORDS});
   for (size_t at = HEADER_WORDS; at < words.size();)
   {
      const auto instruction = ReadInstruction(words, at);
      if (!instruction)
         break;
      at = instruction->GetEnd();
      const auto operands = instruction->operands;
      std::vector<uint32_t> changed = words;
      if (instruction->op == OP_DECORATE && operands.size() == 3 && operands[1] == LOCATION && ((outputs.contains(2) && operands[0] == outputs.at(2)) || (outputs.contains(3) && operands[0] == outputs.at(3))))
         changed[instruction->begin + 3] = 9; // No such output
      else if (instruction->op == OP_EXT_INST_IMPORT)
         changed[instruction->begin + 2] ^= 1;
      else if (instruction->op == OP_CONSTANT && operands.size() == 3 && (operands[2] == 0 || operands[2] == 2))
         changed[instruction->begin + 3] = 77; // Most are of something else
      else
         continue;
      const auto patched = Youngblood::PatchAlbedo(changed, hash);
      accepted += patched.has_value() && (instruction->op != OP_CONSTANT || !OnlyAddsAlbedo(changed, *patched));
      refused_constants += !patched.has_value() && instruction->op == OP_CONSTANT;
   }
   return accepted == 0 && refused_constants == 4; // The black, the indices of the albedo and of the specular color, and of its x
}

std::vector<uint32_t> ReadWords(const std::filesystem::path& path)
{
   std::ifstream file(path, std::ios::binary);
   const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
   std::copy_n(bytes.data(), words.size() * sizeof(uint32_t), reinterpret_cast<char*>(words.data()));
   return words;
}

// The shaders of what the rays hit: each patch, the two of release builds and all in both orders, for Check.py, and refused when a constant that one looks for is another
bool PatchesHits(const std::filesystem::path& folder, const std::filesystem::path& output)
{
   using namespace Luma::Shaders::Spirv;
   using Words = std::vector<uint32_t>;
   constexpr uint32_t RAY_DIRECTION = 5322;
   size_t passed = 0;
   for (const uint32_t hash : Youngblood::LIT_HIT_SHADERS)
   {
      const Words words = ReadWords(folder / std::format("{:08X}.5316.spv", hash));
      const auto write = [&](const char* kind, const std::optional<Words>& patched) {
         if (patched)
            std::ofstream(output / std::format("{:08X}.{}.spv", hash, kind), std::ios::binary).write(reinterpret_cast<const char*>(patched->data()), std::streamsize(patched->size() * sizeof(uint32_t)));
         return patched.has_value();
      };
      const auto lights = Youngblood::PatchHitLights(words, hash), view = Youngblood::PatchHitView(words, hash), ambient = Youngblood::PatchHitAmbient(words, hash);
      if (!IsRayTracing(words) || !write("lights", lights) || !write("view", view) || !write("ambient", ambient))
         return false;
      const auto release = Youngblood::PatchHitAmbient(*view, hash), lit = Youngblood::PatchHitAmbient(*lights, hash);
      if (!lit || !write("release", release) || !write("hits", Youngblood::PatchHitLights(*release, hash)) || !write("hits-reverse", Youngblood::PatchHitView(*lit, hash)))
         return false;
      const auto refuses = [&](auto&& patch, const Words& patched, uint32_t constant) {
         size_t refused = 0;
         for (size_t at = HEADER_WORDS; at < words.size();)
         {
            const auto instruction = ReadInstruction(words, at);
            if (!instruction)
               return false;
            at = instruction->GetEnd();
            // Of the view, what tells it is the ray's direction
            const bool is_constant = constant == RAY_DIRECTION ? instruction->op == OP_DECORATE && instruction->operands.size() == 3 && instruction->operands[2] == constant
                                                               : instruction->op == OP_CONSTANT && instruction->operands.size() == 3 && instruction->operands[2] == constant;
            if (!is_constant && instruction->op != OP_EXT_INST_IMPORT)
               continue;
            Words changed = words;
            changed[instruction->begin + (is_constant ? 3 : 2)] ^= 1;
            refused += !patch(changed, hash);
         }
         Words cut = words;
         cut.back() += 1 << 16;
         return refused == 2 && !patch(cut, hash) && !patch(words, hash ^ 1) && !patch(patched, hash);
      };
      passed += refuses(Youngblood::PatchHitLights, *lights, 4095) && refuses(Youngblood::PatchHitView, *view, RAY_DIRECTION) && refuses(Youngblood::PatchHitAmbient, *ambient, std::bit_cast<uint32_t>(3.14f));
   }
   return passed == Youngblood::LIT_HIT_SHADERS.size();
}

// The two ray generation shaders of the reflections: changed by each patch and by both in either order, valid and right (Check.py), and refused when something that
// a patch looks for isn't there
bool PatchesRays(const std::filesystem::path& folder, const std::filesystem::path& output)
{
   using namespace Luma::Shaders::Spirv;
   using Words = std::vector<uint32_t>;
   const auto by_value = [](const Instruction& instruction, std::initializer_list<float> values) {
      return instruction.op == OP_CONSTANT && instruction.operands.size() == 3 && std::ranges::contains(values, std::abs(std::bit_cast<float>(instruction.operands[2])));
   };
   size_t passed = 0;
   for (const uint32_t hash : Youngblood::RAY_SHADERS)
   {
      const std::string name = std::format("{:08X}.5313.spv", hash);
      std::ifstream file(folder / name, std::ios::binary);
      const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      Words words(bytes.size() / sizeof(uint32_t));
      std::copy_n(bytes.data(), words.size() * sizeof(uint32_t), reinterpret_cast<char*>(words.data()));
      const auto write = [&](const char* kind, const std::optional<Words>& patched) {
         if (patched)
            std::ofstream(output / std::format("{:08X}.{}.spv", hash, kind), std::ios::binary).write(reinterpret_cast<const char*>(patched->data()), std::streamsize(patched->size() * sizeof(uint32_t)));
         return patched.has_value();
      };
      const auto jitter = Youngblood::PatchRayJitter(words, hash), offset = Youngblood::PatchRayOffset(words, hash);
      if (!IsRayTracing(words) || !write("jitter", jitter) || !write("offset", offset) || !write("rays", Youngblood::PatchRayOffset(*jitter, hash)) || !write("reverse", Youngblood::PatchRayJitter(*offset, hash)))
         return false;
      const auto lobe = Youngblood::PatchRayLobe(words, hash);
      const bool is_opaque = hash == Youngblood::RAY_SHADERS[0]; // The glass has no lobe
      if (lobe.has_value() != is_opaque || (lobe && (!write("lobe", lobe) || !write("all", Youngblood::PatchRayLobe(*Youngblood::PatchRayOffset(*jitter, hash), hash)) || Youngblood::PatchRayLobe(*lobe, hash))))
         return false;
      // The random numbers are only the opaque surfaces', the pane's distance is only the glass'. With all before them and the other way around.
      const auto own = [is_opaque, hash](const Words& module) { return is_opaque ? Youngblood::PatchRayNoise(module, hash) : Youngblood::PatchGlassRays(module, hash); };
      const auto other = [is_opaque, hash](const Words& module) { return is_opaque ? Youngblood::PatchGlassRays(module, hash) : Youngblood::PatchRayNoise(module, hash); };
      const auto changed = own(words);
      if (other(words) || !write(is_opaque ? "noise" : "glass", changed) || own(*changed))
         return false;
      const auto first = Youngblood::PatchRayOffset(*changed, hash), last = own(is_opaque ? *Youngblood::PatchRayLobe(*Youngblood::PatchRayOffset(*jitter, hash), hash) : *Youngblood::PatchRayOffset(*jitter, hash));
      if (!first || !write("every", last) || !write("every-reverse", Youngblood::PatchRayJitter(*first, hash)))
         return false;
      const auto refuses = [&](auto&& patch, const Words& patched, std::initializer_list<float> constants) {
         size_t refused = 0, tried = 0;
         for (size_t at = HEADER_WORDS; at < words.size();)
         {
            const auto instruction = ReadInstruction(words, at);
            if (!instruction)
               return false;
            at = instruction->GetEnd();
            const bool is_constant = by_value(*instruction, constants);
            if (!is_constant && instruction->op != OP_EXT_INST_IMPORT)
               continue;
            Words changed = words;
            changed[instruction->begin + (is_constant ? 3 : 2)] ^= 1;
            refused += !patch(changed, hash);
            tried++;
         }
         Words cut = words;
         cut.back() += 1 << 16;
         return tried > constants.size() && refused == tried && !patch(cut, hash) && !patch(words, hash ^ 1) && !patch(patched, hash);
      };
      passed += refuses(Youngblood::PatchRayJitter, *jitter, {0.25f}) && refuses(Youngblood::PatchRayOffset, *offset, {Youngblood::GAME_RAY_OFFSET.x, Youngblood::GAME_RAY_OFFSET.y}) && (!is_opaque || refuses(Youngblood::PatchRayLobe, *lobe, {Youngblood::GAME_RAY_LOBE})) &&
         (is_opaque ? refuses(Youngblood::PatchRayNoise, *changed, {16777216.f}) : refuses(Youngblood::PatchGlassRays, *changed, {Youngblood::GLASS_END}));
   }
   return passed == Youngblood::RAY_SHADERS.size();
}

// Both glass shaders, alone and as PatchScene changes them, for RayCheck.py
bool PatchesGlass(const std::filesystem::path& folder, const std::filesystem::path& output)
{
   using namespace Luma::Shaders::Spirv;
   using namespace Luma::Shaders::Patching;
   size_t passed = 0;
   for (const uint32_t hash : Youngblood::GLASS_SHADERS)
   {
      const std::vector<uint32_t> words = ReadWords(folder / std::format("{:08X}.ps.spv", hash));
      const auto scaled = Youngblood::PatchScaledShader(words, hash);
      const auto alone = Youngblood::PatchGlass(words, hash), glass = scaled ? Youngblood::PatchGlass(*scaled, hash) : alone;
      const auto scene = glass ? ClampSpirvOutput0(*glass, OutputClamp::Floor, 0xF, Youngblood::GetSceneOutputs(hash)) : std::nullopt;
      if (!alone || !scene || !Youngblood::MayCountPixels(hash) || Youngblood::PatchGlass(*alone, hash) || Youngblood::PatchGlass(words, hash ^ 1))
         return false;
      for (const auto& [kind, module] : {std::pair("panes", &*alone), std::pair("panes-scene", &*scene)})
         std::ofstream(output / std::format("{:08X}.{}.spv", hash, kind), std::ios::binary).write(reinterpret_cast<const char*>(module->data()), std::streamsize(module->size() * sizeof(uint32_t)));
      size_t refused = 0, tried = 0;
      for (size_t at = HEADER_WORDS; at < words.size();)
      {
         const auto instruction = ReadInstruction(words, at);
         if (!instruction)
            return false;
         at = instruction->GetEnd();
         const auto operands = instruction->operands;
         const bool is_scale = instruction->op == OP_CONSTANT && operands.size() == 3 && operands[2] == std::bit_cast<uint32_t>(0.01f);
         const bool is_position = instruction->op == OP_DECORATE && operands.size() == 3 && operands[1] == BUILT_IN && operands[2] == 15;
         if (!is_scale && !is_position && instruction->op != OP_EXT_INST_IMPORT)
            continue;
         std::vector<uint32_t> changed = words;
         changed[instruction->begin + (instruction->op == OP_EXT_INST_IMPORT ? 2 : 3)] ^= 1;
         refused += !Youngblood::PatchGlass(changed, hash);
         tried++;
      }
      std::vector<uint32_t> cut = words;
      cut.back() += 1 << 16;
      passed += tried == 3 && refused == tried && !Youngblood::PatchGlass(cut, hash);
   }
   return passed == Youngblood::GLASS_SHADERS.size();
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
   size_t albedos = 0, wrong_albedos = 0, strict_albedos = 0;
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
      const auto write = [&](const std::vector<uint32_t>& module, const char* kind) {
         std::ofstream(std::filesystem::path(arguments[2]) / (name.substr(0, 8) + kind), std::ios::binary).write(reinterpret_cast<const char*>(module.data()), std::streamsize(module.size() * sizeof(uint32_t)));
      };
      const auto albedo = Youngblood::PatchAlbedo(words, hash);
      if (albedo.has_value() != std::ranges::contains(Youngblood::ALBEDO_SHADERS, hash) || (albedo && !OnlyAddsAlbedo(words, *albedo)))
      {
         std::printf("     %s: wrong albedo\n", name.c_str());
         wrong_albedos++;
      }
      else if (albedo)
      {
         // As PatchScene does, before and after the albedo
         const auto patch_scene = [hash](const std::vector<uint32_t>& module) {
            using namespace Luma::Shaders::Patching;
            const std::vector<uint32_t> scaled = (Youngblood::MayCountPixels(hash) ? Youngblood::PatchScaledShader(module, hash) : std::nullopt).value_or(module);
            const uint32_t outputs = Youngblood::GetSceneOutputs(hash);
            return outputs != 0 ? ClampSpirvOutput0(scaled, OutputClamp::Floor, 0xF, outputs) : std::optional(scaled);
         };
         const auto scene_first = patch_scene(words), albedo_first = patch_scene(*albedo);
         const auto both = scene_first ? Youngblood::PatchAlbedo(*scene_first, hash) : std::nullopt;
         const bool fits = both && albedo_first && OnlyAddsAlbedo(*scene_first, *both) && albedo_first->size() == both->size() && (*albedo_first)[Luma::Shaders::Spirv::BOUND_WORD] == (*both)[Luma::Shaders::Spirv::BOUND_WORD];
         if (!fits || Youngblood::PatchAlbedo(*albedo, hash))
         {
            std::printf("     %s: wrong albedo with the scene's patches, or twice\n", name.c_str());
            wrong_albedos++;
            continue;
         }
         albedos++;
         write(*albedo, ".albedo.spv");
         write(*both, ".scene-albedo.spv");
         write(*albedo_first, ".albedo-scene.spv");
         strict_albedos += RefusesOthers(words, hash);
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
   check("the rays of both ray generation shaders, never twice, and of none that isn't as expected", PatchesRays(arguments[1], arguments[2]));
   check("the reflections of both glass shaders, never twice, and of none that isn't as expected", PatchesGlass(arguments[1], arguments[2]));
   check("the light of all 8 shaders of what the rays hit, never twice, and of none that isn't as expected", PatchesHits(arguments[1], arguments[2]));
   std::printf("     %zu pixel shaders, %zu to the scene: %zu with the texture grid, %zu with the highlight, %zu by their hash\n", shaders, scene, grids, highlights, by_hash.size());
   check("the grid of 72 materials, no highlight, the depth of field's 3, the raindrops' 2 and the spectre's 4", grids == 72 && highlights == 0 && by_hash.size() == Youngblood::WATER_DEPTH_READERS.size() + Youngblood::RAINDROPS.size() + Youngblood::SPECTRES.size());
   check("the spectre's pattern and both sums of its last frame's position", spectres == Youngblood::SPECTRES.size());
   check("none missed, none that Luma doesn't patch, and none cut short", missed == 0);
   check("the scene's shaders are all there, and output 1 is a color where the list says so", scene == Youngblood::SCENE_SHADERS.size() && wrong_outputs == 0);
   check("the albedo of 20 shaders and of no other, alone and with the scene's patches in both orders, never twice", albedos == Youngblood::ALBEDO_SHADERS.size() && wrong_albedos == 0);
   check("no albedo from a module that isn't as expected", strict_albedos == Youngblood::ALBEDO_SHADERS.size());
   return failures;
}
