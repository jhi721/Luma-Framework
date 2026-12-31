// Which tonemaps of DOOM (2016) Luma draws itself, and which passes read its 16 bit scene and canvas (TonemapCanvas.hpp). Also which of the game's shaders
// are clamped for its 16 bit images (SceneShaders.hpp), and the mark of a video in limited range (Videos.hpp). Built and run by Check.py. Exit code: the failures.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>

#include "SceneShaders.hpp"
#include "TonemapCanvas.hpp"
#include "Videos.hpp"

namespace {
int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

// As captured in the game
Doom::TonemapInputs GetCaptured()
{
   Doom::TonemapInputs inputs = {};
   inputs.high[0] = {0.f, 0.f, 1.f / 3840.f, 1.f / 2160.f};
   inputs.high[1] = {0.f, 1.f, 1.f, 5.f};
   inputs.high[3] = {1.f, 0.f, 1.f, 1.f};
   inputs.high[7] = {2.f, 2.f, 0.075f, -0.5f};
   inputs.high[16] = {16076.3f, 1260.7f, 4479.5f, 1.f};
   inputs.high[19] = {512.f, 512.f, 0.f, 0.f};
   inputs.low[0] = {1.f, 1.f, 1.f, 1.f};
   return inputs;
}

bool CanDrawWith(int row, Doom::float4 value)
{
   Doom::TonemapInputs inputs = GetCaptured();
   inputs.high[row] = value;
   return Doom::CanDrawTonemap(inputs);
}

bool IsSize(Doom::uint2 size, uint32_t x, uint32_t y)
{
   return size.x == x && size.y == y;
}

// The callbacks' state over frames, as Main.cpp keeps it: what a tonemap leaves is gone after one final pass
struct Game
{
   static constexpr Doom::uint2 SIZE = {3840, 2160};
   uint64_t canvas = 1; // Luma's texture now
   uint64_t frame = 100;
   std::optional<Doom::ImageTwin> drawn;

   void Tonemap(bool draws, uint64_t target = 10, bool dispatch = false)
   {
      drawn.reset();
      if (draws)
         drawn = {.luma_image = canvas, .game_image = target, .size = SIZE, .frame = frame, .dispatch = dispatch};
   }

   bool Final(uint64_t image = 10, bool dispatch = false, Doom::uint2 size = SIZE)
   {
      return Doom::IsTwinOf(std::exchange(drawn, std::nullopt), {.luma_image = canvas, .game_image = image, .size = size, .frame = frame, .dispatch = dispatch});
   }
};

// The same for the scene, whose image each pass writes to the other of Luma's two textures and to a target of the game's
struct SceneGame
{
   static constexpr uint64_t ACCUMULATION = 20, POST_0 = 21, POST_1 = 22;
   std::array<uint64_t, 2> textures = {1, 2};
   uint64_t frame = 100;
   Doom::uint2 size = {3840, 2160};
   Doom::SceneTwin scene;

   std::optional<size_t> Find(uint64_t image, bool dispatch) const
   {
      for (size_t i = 0; i < textures.size(); i++)
      {
         if (Doom::IsTwinOf(scene.drawn, {.luma_image = textures[i], .game_image = image, .size = size, .frame = frame, .dispatch = dispatch}))
            return i;
      }
      return std::nullopt;
   }

   void Taa(Doom::SceneFallback fallback = Doom::SceneFallback::None, bool dispatch = false)
   {
      scene.Drop(fallback);
      if (fallback == Doom::SceneFallback::None)
         scene.Keep({.luma_image = textures[0], .game_image = ACCUMULATION, .size = size, .frame = frame, .dispatch = dispatch});
   }

   void MotionBlur(uint64_t source, uint64_t target, bool dispatch = false, bool enabled = true)
   {
      if (!scene.drawn)
         return;
      const std::optional<size_t> read = Find(source, dispatch);
      if (!read)
         return scene.Drop(Doom::SceneFallback::OtherImage);
      scene.Keep({.luma_image = textures[enabled ? 1 - *read : *read], .game_image = target, .size = size, .frame = frame, .dispatch = dispatch});
   }

   void Blur(uint64_t source)
   {
      if (scene.Holds(source))
         scene.Drop(Doom::SceneFallback::Blurred);
   }

   // Luma's texture that it reads, 0 for the game's image
   uint64_t Tonemap(uint64_t source, bool dispatch = false)
   {
      const std::optional<size_t> read = Find(source, dispatch);
      scene.drawn.reset();
      return read ? textures[*read] : 0;
   }
};

void CheckScene()
{
   using enum Doom::SceneFallback;
   constexpr uint64_t ACCUMULATION = SceneGame::ACCUMULATION, POST_0 = SceneGame::POST_0, POST_1 = SceneGame::POST_1;
   Check("the scene is the game's when it's off, or asynchronous as the engine says", Doom::FindSceneFallback(false, true, false) == Off && Doom::FindSceneFallback(true, false, false) == Asynchronous && Doom::FindSceneFallback(true, true, true) == None);
   Check("without the engine a dispatch may be asynchronous, a draw isn't", Doom::FindSceneFallback(true, std::nullopt, true) == Asynchronous && Doom::FindSceneFallback(true, std::nullopt, false) == None);

   SceneGame game;
   game.Taa();
   game.MotionBlur(ACCUMULATION, POST_0);
   game.MotionBlur(POST_0, POST_1);
   Check("the two passes of the motion blur go from one texture to the other and back", game.Tonemap(POST_1) == 1);
   Check("a second tonemap without a TAA: the game's image", game.Tonemap(POST_1) == 0);
   game.Taa();
   game.MotionBlur(ACCUMULATION, POST_0, false, false);
   Check("with the motion blur off, its one pass is the game's copy: Luma's image from before it", game.Tonemap(POST_0) == 1);
   game.Taa(None, true);
   game.MotionBlur(ACCUMULATION, POST_0, true);
   game.MotionBlur(POST_0, POST_1, true);
   Check("as dispatches: Luma's", game.Tonemap(POST_1, true) == 1);
   game.Taa();
   game.MotionBlur(ACCUMULATION, POST_0, true);
   Check("a draw, then a dispatch: the game's", game.Tonemap(POST_0, true) == 0 && game.scene.fallback == OtherImage);
   game.Taa();
   game.MotionBlur(ACCUMULATION, POST_0);
   Check("the tonemap of another image: the game's", game.Tonemap(POST_1) == 0);
   game.Taa();
   game.MotionBlur(POST_1, POST_0);
   Check("a motion blur of another image: the game's", game.Tonemap(POST_0) == 0 && game.scene.fallback == OtherImage);
   game.Taa();
   game.MotionBlur(ACCUMULATION, POST_0);
   game.Blur(POST_0);
   Check("the game's own blur of it: the game's", game.Tonemap(POST_0) == 0 && game.scene.fallback == Blurred);
   game.Taa();
   game.MotionBlur(ACCUMULATION, POST_0);
   game.Blur(POST_1);
   Check("a blur of another image: Luma's", game.Tonemap(POST_0) == 2);
   game.Taa();
   game.MotionBlur(ACCUMULATION, POST_0);
   game.frame += 2;
   Check("a scene of before a loading screen: the game's", game.Tonemap(POST_0) == 0);
   game.Taa();
   game.Taa(NoUpscaler);
   game.MotionBlur(ACCUMULATION, POST_0);
   Check("the game's TAA in the next frame: the game's, with the reason", game.Tonemap(POST_0) == 0 && game.scene.fallback == NoUpscaler);
   game.Taa();
   game.size = {2560, 1440};
   Check("another resolution, at the same handles: the game's", game.Tonemap(ACCUMULATION) == 0);
   game.Taa();
   game.textures = {3, 4};
   Check("Luma's textures were made again (another Render Scale): the game's", game.Tonemap(ACCUMULATION) == 0);
}

void CheckMotionBlur()
{
   Check("a pass covers its target", Doom::CoversTarget({0.f, 0.f, 1.f / 3840.f, 1.f / 2160.f}, {3840, 2160}));
   Check("not one of a part, or that doesn't start in the corner", !Doom::CoversTarget({0.f, 0.f, 1.f / 3840.f, 1.f / 2160.f}, {1920, 1080}) && !Doom::CoversTarget({0.1f, 0.f, 0.9f / 3840.f, 1.f / 2160.f}, {3840, 2160}) && !Doom::CoversTarget({0.f, 0.1f, 1.f / 3840.f, 0.9f / 2160.f}, {3840, 2160}) && !Doom::CoversTarget({0.f, 0.f, 1.f / 1920.f, 1.f / 2160.f}, {3840, 2160}) && !Doom::CoversTarget({0.f, 0.f, 1.f / 3840.f, 1.f / 1080.f}, {3840, 2160}) && !Doom::CoversTarget({}, {64, 32}));
   constexpr std::array<uint32_t, 12> HASHES = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
   bool passed = true;
   for (uint32_t i = 0; i < HASHES.size(); i++)
      passed &= Doom::GetBlurQuality(HASHES, i + 1) == i / 2 - (i >= 6 ? 3 : 0);
   Check("the quality of each of the motion blur's shaders", passed);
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
   Check("a plain frame is Luma's to draw", Doom::CanDrawTonemap(GetCaptured()));
   Check("not a power up, an overlay, a vision, the interference or a moved view",
      !CanDrawWith(6, {1.f, 1.f, 1.f, 0.5f}) && !CanDrawWith(9, {0.3f, 0.3f, 0.5f, 0.f}) && !CanDrawWith(11, {0.3f, 0.3f, 0.5f, 0.f}) && !CanDrawWith(13, {1.f, 0.f, 0.f, 0.f}) &&
         !CanDrawWith(14, {1.f, 0.f, 0.f, 0.f}) && !CanDrawWith(20, {1.f, 0.f, 0.f, 0.f}) && !CanDrawWith(21, {0.1f, 0.f, 0.f, 0.f}) &&
         !CanDrawWith(0, {0.5f, 0.f, 1.f / 3840.f, 1.f / 2160.f}));
   Check("the double vision, desaturation, fade and lens flares are", CanDrawWith(22, {0.5f, 0.f, 0.f, 0.f}) && CanDrawWith(23, {1.f, 0.f, 0.f, 0.f}) && CanDrawWith(24, {0.f, 0.f, 0.f, 1.f}) && CanDrawWith(3, {1.f, 0.f, 0.f, 1.2f}));

   Check("the drawn part: whole at 100%, up to the next pixel below", IsSize(Doom::GetScaledSize({3840, 2160}, {1.f, 1.f, 1.f, 1.f}), 3840, 2160) && IsSize(Doom::GetScaledSize({3840, 2160}, {0.5f, 0.5f, 2.f, 2.f}), 1920, 1080) && IsSize(Doom::GetScaledSize({1921, 1081}, {0.5f, 0.5f, 2.f, 2.f}), 961, 541));
   constexpr float NOT_A_NUMBER = std::numeric_limits<float>::quiet_NaN();
   Check("whole for a scale that makes no sense", IsSize(Doom::GetScaledSize({64, 32}, {0.f, NOT_A_NUMBER, 0.f, 0.f}), 64, 32) && IsSize(Doom::GetScaledSize({64, 32}, {2.f, -1.f, 0.f, 0.f}), 64, 32));

   Game game;
   game.Tonemap(true);
   Check("a tonemap and its final pass: Luma's canvas", game.Final());
   Check("a second final pass, without a tonemap: the game's image", !game.Final());
   game.frame++;
   Check("a loading screen or a menu, without a tonemap: the game's", !game.Final());
   game.Tonemap(true);
   game.frame++;
   Check("a present between the two passes: Luma's", game.Final());
   game.Tonemap(true);
   game.frame += 2;
   Check("the final pass of a later frame: the game's", !game.Final());
   game.Tonemap(true);
   game.Tonemap(false);
   Check("a tonemap that the game drew after Luma's: the game's", !game.Final());
   game.Tonemap(true);
   Check("another image than the tonemap's (FXAA, SMAA, another view): the game's", !game.Final(11));
   game.Tonemap(true, 10, true);
   Check("a dispatch, then a draw: the game's", !game.Final(10, false));
   game.Tonemap(true, 10, false);
   Check("a draw, then a dispatch: the game's", !game.Final(10, true));
   game.Tonemap(true, 10, true);
   Check("both as dispatches: Luma's", game.Final(10, true));
   game.Tonemap(true);
   game.canvas = 2;
   Check("Luma's texture was made again: the game's", !game.Final());
   game.Tonemap(true);
   game.canvas = 0;
   Check("Luma's texture is gone: the game's", !game.Final());
   game.canvas = 1;
   game.Tonemap(true);
   Check("another size, at the same handle: the game's", !game.Final(10, false, {1920, 1080}));
   CheckScene();
   CheckMotionBlur();
   CheckSceneShaders();
   CheckLimitedRange();
   return failures;
}
