// Which of DOOM (2016)'s shaders are clamped for its 16 bit images (SceneShaders.hpp), and the mark of a video in limited range (Videos.hpp). Built and run by
// Check.py. Exit code: the failures.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

#include "SceneShaders.hpp"
#include "Videos.hpp"

namespace {
int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

// Each with the hash of the game's AMD set. The two exceptions are in the lists of the game's own pipelines, so a list made again can bring them back.
void CheckSceneShaders()
{
   constexpr auto SUBTRACT = std::to_array<uint32_t>({0xABDA2060, 0xB16A2CC5, 0xD238F1CE, 0xD81EBE8E}); // ca_artifact_progress, particle/hud/glare
   constexpr auto PASSES = std::to_array<uint32_t>({0x09C364F3, 0x57C6407B, 0x2AB648CD, 0x00DF0BF0, 0x86BBF22B, 0x9A5D0A17}); // TAA, motion blur, downsample
   constexpr auto UNLIMITED = std::to_array<uint32_t>({0x0541A45E, 0xD7DA93BA, 0x5FE4084D, 0x6B52E823, 0x3145356A, 0xAA11EBA0}); // basicblend, particle/hud/blend and liquidblend
   constexpr auto GUI = std::to_array<uint32_t>({0xAF83CF82}); // guiblend_coacgy
   Check("clamped: the passes of the scene, not the draws that subtract from it", std::ranges::all_of(PASSES, Doom::DrawsToScene) && std::ranges::none_of(SUBTRACT, Doom::DrawsToScene));
   Check("the alpha limited to 1: the GUI's, not the ones whose picture has it above 1", std::ranges::all_of(GUI, Doom::LimitsAlpha) && std::ranges::all_of(UNLIMITED, Doom::DrawsToScene) && std::ranges::none_of(UNLIMITED, Doom::LimitsAlpha));
}

void CheckLimitedRange()
{
   constexpr std::array<Doom::float4, 5> COLORS = {{{1.f, 1.f, 1.f, 0.5f}, {1.f, 0.7f, 0.3f, 1.f}, {0.4f, 1.5f, 0.8f, 0.6f}, {0.2f, 0.f, 0.3f, 2.f}, {-1.f, 0.01f, 0.f, 1.f}}};
   // As the game's shader
   const auto is_same = [](float a, float a_factor, float b, float b_factor) { return std::abs(std::clamp(a, 0.f, 1.f) * a_factor - std::clamp(b, 0.f, 1.f) * b_factor) < 1e-6f; };
   bool same = true, marked = true;
   for (const Doom::float4& color : COLORS)
   {
      const Doom::float4 result = Doom::MarkLimitedRange(color).value_or(Doom::float4{});
      marked &= std::max({result.x, result.y, result.z}) == 65536.f;
      same &= is_same(color.x, color.w, result.x, result.w) && is_same(color.y, color.w, result.y, result.w) && is_same(color.z, color.w, result.z, result.w);
   }
   Check("a video's color marked for the limited range: the same in the game's shader", same && marked);
   Check("none for black", !Doom::MarkLimitedRange({0.f, -1.f, 0.f, 1.f}));
}
} // namespace

int main()
{
   CheckSceneShaders();
   CheckLimitedRange();
   return failures;
}
