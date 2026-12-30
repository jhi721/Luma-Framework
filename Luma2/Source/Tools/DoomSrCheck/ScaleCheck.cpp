// DOOM (2016)'s scene below 100%: the sizes, what Luma writes to the engine's variables and gives back (ResolutionScale.hpp), the engine's code that
// it changes (Engine.hpp) or takes the videos from (Videos.hpp), on made up memory and, given its path, in the game's executable, and the trap for the draws that a scale breaks
// (ScaleTrap.hpp). Built and run by Check.py. Exit code: the failures.
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "Engine.hpp"
#include "ResolutionScale.hpp"
#include "ScaleTrap.hpp"
#include "TaaInputs.hpp"
#include "Videos.hpp"

namespace {
int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

void CheckSizes()
{
   bool whole = true, near_ratio = true;
   for (uint32_t step = 0; step < 200; step++) // From 50% on, a quarter of a percent each
   {
      const float ratio = Doom::MIN_RENDER_SCALE + float(step) / 400.f;
      const auto get_scene = [ratio](uint32_t size) {
         const float fraction = Doom::FindFraction(size, ratio);
         return std::array{float(Doom::GetSceneSize({size, size}, {fraction, fraction}).x), std::ceil(float(size) * fraction)};
      };
      for (const uint32_t size : {1280u, 1366u, 1600u, 1680u, 1920u, 2560u, 3440u, 3840u, 5120u, 7680u, 720u, 768u, 800u, 900u, 1024u, 1050u, 1080u, 1200u, 1440u, 2160u, 2880u, 4320u})
         whole &= get_scene(size)[0] == get_scene(size)[1] || (size == 1366 && ratio > 0.6f && ratio < 0.66f);
      for (uint32_t size = 480; size <= 8192; size++)
         near_ratio &= std::abs(get_scene(size)[0] - float(size) * ratio) < 12.f;
   }
   Check("the scene, rounded down, and the post process, rounded up, are the same size from 50 to 100% of the displays', but for 1366 at 60 to 66%", whole);
   Check("of any size it is the ratio's to 12 pixels", near_ratio);
   const auto get_size = [](float ratio) {
      return Doom::GetSceneSize({3840, 2160}, {Doom::FindFraction(3840, ratio), Doom::FindFraction(2160, ratio)});
   };
   const auto is = [](Doom::uint2 size, uint32_t x, uint32_t y) { return size.x == x && size.y == y; };
   Check("of 3840x2160: 3840x2160, 2560x1440, 2227x1251 and 1920x1080", is(get_size(1.f), 3840, 2160) && is(get_size(2.f / 3.f), 2560, 1440) && is(get_size(0.58f), 2227, 1251) && is(get_size(0.5f), 1920, 1080));
   Check("the motion blur's tiles: 60x33 for 3840x2160, 40x22 for 2560x1440, never none", is(Doom::GetTileMapSize({3840, 2160}), 60, 33) && is(Doom::GetTileMapSize({2560, 1440}), 40, 22) && is(Doom::GetTileMapSize({32, 32}), 1, 1));
   Check("8, 8, 16, 32 and 32 phases at 100, 90, 67, 58 and 50%, and no others below 50 or above 100%", Doom::GetScaledJitterPhases(1.f) == 8 && Doom::GetScaledJitterPhases(0.9f) == 8 && Doom::GetScaledJitterPhases(2.f / 3.f) == 16 && Doom::GetScaledJitterPhases(0.58f) == 32 && Doom::GetScaledJitterPhases(0.5f) == 32 && Doom::GetScaledJitterPhases(0.1f) == 32 && Doom::GetScaledJitterPhases(2.f) == 8);
   Check("a fraction is Luma's within a rounding, not another's", Doom::IsFraction({std::nextafter(0.5f, 1.f), 0.5f, 2.f, 2.f}, {0.5f, 0.5f}) && !Doom::IsFraction({0.5f, 0.501f, 2.f, 2.f}, {0.5f, 0.5f}));
}

// The game's weights: a Gaussian around the pixel's sample, whose y is up
Doom::TaaHighFrequency GetConstants(uint32_t phase)
{
   const Doom::float2 jitter = Doom::GetJitter(phase);
   std::array<float, 9> kernel;
   for (int i = 0; i < 9; i++)
   {
      const float x = float(i % 3 - 1) - jitter.x, y = float(i / 3 - 1) + jitter.y;
      kernel[i] = std::exp(-1.1f * (x * x + y * y));
   }
   Doom::TaaHighFrequency constants = {};
   constants.filter_weights_3_4 = {{{kernel[0], kernel[1], kernel[2], kernel[3]}, {kernel[4], kernel[5], kernel[6], kernel[7]}}};
   return constants;
}

void CheckPhases()
{
   bool known = true, alone = true;
   for (uint32_t phase = 0; phase < 32; phase++)
   {
      known &= Doom::FindJitterPhase(GetConstants(phase), phase) == phase;
      alone &= phase >= 8 || Doom::FindJitterPhase(GetConstants(phase)) == phase;
   }
   Check("the engine's phase, all 32 of them, and the first 8 without it", known && alone);
   Check("none for the engine's phase of another frame", !Doom::FindJitterPhase(GetConstants(20), 21) && !Doom::FindJitterPhase(GetConstants(20)));
   Check("the constants' phase over the engine's", Doom::FindJitterPhase(GetConstants(3), 20) == 3);
}

// The engine's variables. Its own code writes the virtual textures' bias in each frame, once more after its setting changed.
struct Access
{
   Doom::CVarValues values = {0.f, 0.f, 0.f, 1.f, -1.f, 0.f, 1.f, 4.f};
   Doom::CVar refused = Doom::CVar::Count;
   int writes = 0;

   float& operator[](Doom::CVar cvar) { return values[size_t(cvar)]; }

   float Get(Doom::CVar cvar) const { return values[size_t(cvar)]; }

   void Set(Doom::CVar cvar, float value)
   {
      writes++;
      if (cvar != refused)
         values[size_t(cvar)] = value;
   }
};

void CheckControl()
{
   using enum Doom::CVar;
   const Doom::ScaleTarget half = {.fraction = {0.5f, 0.5f}, .bias = -1.f}, quality = {.fraction = {0.75f, 0.625f}, .bias = -0.5f};
   const Access vanilla;
   Access engine;
   Doom::ScaleControl control;
   Check("nothing is written at 100%", control.Update(engine, std::nullopt) && engine.writes == 0 && !control.IsActive());
   bool updated = control.Update(engine, half);
   const bool deferred = engine[VtBias] == -1.f;
   engine[VtBias] = 0.f; // The engine's, once
   updated &= control.Update(engine, half);
   Check("at 50%: the fractions, the bias on top of the vanilla one, its feedback, no asynchronous post process, and a quarter of the queries' pixels", updated && deferred && engine.values == Doom::CVarValues{1.f, 0.5f, 0.5f, 0.f, -2.f, -1.f, 0.f, 1.f});
   engine.writes = 0;
   Check("nothing is written while nothing changes", control.Update(engine, half) && engine.writes == 0);
   Check("another scale", control.Update(engine, quality) && engine.values == Doom::CVarValues{1.f, 0.75f, 0.625f, 0.f, -1.5f, -0.5f, 0.f, 2.f});
   const auto get_pixels = [](float own, float ratio) { return Doom::GetWanted({.fraction = {ratio, ratio}}, own)[size_t(QueryThreshold)]; };
   Check("the queries' pixels: whole, one at least, never above the engine's own", get_pixels(4.f, 0.67f) == 2.f && get_pixels(4.f, 0.95f) == 4.f && get_pixels(16.f, 0.5f) == 4.f && get_pixels(1.f, 0.5f) == 1.f && get_pixels(0.f, 0.5f) == 0.f);
   Check("back at 100%, or with the upscaler off: all as before", control.Update(engine, std::nullopt) && engine.values == vanilla.values && !control.IsActive());

   // The menu's slider at 80% before, and moved to 90% and to 100% while Luma scales
   engine[ScaleEnable] = 1.f;
   engine[ScaleX] = engine[ScaleY] = 0.8f;
   control.Update(engine, half);
   const bool replaced = engine[ScaleX] == 0.5f;
   control.Update(engine, std::nullopt);
   Check("over the game's own slider, which is given back", replaced && engine[ScaleEnable] == 1.f && engine[ScaleX] == 0.8f && engine[ScaleY] == 0.8f);
   control.Update(engine, half);
   engine[ScaleX] = engine[ScaleY] = 0.9f;
   control.Update(engine, half);
   const bool kept = engine[ScaleX] == 0.5f;
   control.Update(engine, std::nullopt);
   Check("the slider moved meanwhile: Luma's scale, then the slider's", kept && engine[ScaleEnable] == 1.f && engine[ScaleX] == 0.9f);
   control.Update(engine, half);
   engine[ScaleEnable] = 0.f;
   engine[ScaleX] = engine[ScaleY] = 1.f;
   control.Update(engine, half);
   control.Update(engine, std::nullopt);
   Check("the slider moved to 100% meanwhile", engine[ScaleEnable] == 0.f && engine[ScaleX] == 1.f);

   Access fresh;
   Doom::ScaleControl fresh_control;
   fresh_control.Update(fresh, half);
   fresh[ScaleEnable] = 1.f; // As Luma left it
   fresh[ScaleX] = fresh[ScaleY] = 0.9f;
   fresh_control.Update(fresh, half);
   fresh_control.Update(fresh, std::nullopt);
   Check("the slider moved from 100% meanwhile: it's on afterwards", fresh[ScaleEnable] == 1.f && fresh[ScaleX] == 0.9f);

   bool restored = true;
   for (size_t i = 0; i < Doom::CVAR_COUNT; i++)
   {
      Access stubborn;
      stubborn.refused = Doom::CVar(i);
      Doom::ScaleControl other;
      const bool first = other.Update(stubborn, half);
      const bool second = other.Update(stubborn, half);
      restored &= (!first || !second) && stubborn.values == vanilla.values;
   }
   Check("a variable that the engine doesn't take: refused, all as before", restored);
}

void CheckConstants()
{
   constexpr float W = 3840.f, H = 2160.f;
   constexpr std::array<std::array<Doom::float4, 3>, 2> FULL = {{{{{W, H, 1.f / W, 1.f / H}, {1.1f}, {0.f, 0.f, 0.f, 0.02f}}}, {{{1.f, 1.f, 1.f, 1.f}, {2.f}, {3.f, 4.f}}}}};
   auto constants = FULL;
   constants[0][0].z *= 0.5f;
   constants[0][0].w *= 0.5f;
   constants[1][0].x = constants[1][0].y = 0.5f;
   Doom::MakeFullRange(&constants);
   Check("the final pass's constants of 50% become the ones of 100%, the rest of them kept", constants == FULL);
   const Doom::uint2 size = {3840, 2160};
   const auto is_full = [](const std::optional<Doom::float4>& found, Doom::float4 wanted) {
      return found && std::abs(found->x - wanted.x) < 1e-6f && std::abs(found->y - wanted.y) < 1e-6f && std::abs(found->z - wanted.z) < 1e-9f && std::abs(found->w - wanted.w) < 1e-9f;
   };
   const Doom::float4 full = {0.f, 0.f, 1.f / 3840.f, 1.f / 2160.f}, flipped = {0.f, 1.f, 1.f / 3840.f, -1.f / 2160.f};
   Check("the wipe's coordinates of 50% and of 67 and 58% become the whole image's, upside down too", is_full(Doom::FindFullRangeTransform({0.f, 0.f, 0.5f / 3840.f, 0.5f / 2160.f}, size), full) && is_full(Doom::FindFullRangeTransform({0.f, 0.f, 0.67f / 3840.f, 0.58f / 2160.f}, size), full) && is_full(Doom::FindFullRangeTransform({0.f, 0.5f, 0.5f / 3840.f, -0.5f / 2160.f}, size), flipped));
   Check("not those of the whole image, of a smaller target, or empty ones", !Doom::FindFullRangeTransform(full, size) && !Doom::FindFullRangeTransform(flipped, size) && !Doom::FindFullRangeTransform({0.f, 0.f, 1.f / 1920.f, 1.f / 1080.f}, size) && !Doom::FindFullRangeTransform({}, size));
   Check("scaled or not", Doom::IsScaled({0.5f, 1.f, 1.f, 1.f}) && Doom::IsScaled({1.f, 0.5f, 1.f, 1.f}) && !Doom::IsScaled({1.f, 1.f, 0.f, 0.f}));

   Doom::ImageSet<4> images;
   images.Set(1, true);
   images.Set(2, true);
   images.Set(0, true);
   const bool both = images.Has(1) && images.Has(2) && !images.Has(3) && !images.Has(0);
   images.Set(1, false);
   images.Set(3, false);
   Check("the full size images: until a tonemap draws a scaled one there", both && !images.Has(1) && images.Has(2) && !images.Has(3));
   for (uint64_t image = 10; image < 14; image++)
      images.Set(image, true);
   Check("the last 4 are known", !images.Has(2) && images.Has(10) && images.Has(13));
   images.Set(10, true);
   images.Set(14, true);
   Check("one set again is the last", images.Has(10) && !images.Has(11) && images.Has(12) && images.Has(13) && images.Has(14));
}

void CheckVideos()
{
   std::array<std::byte, 0x100> video = {}, frame = {}, bink = {}, image = {};
   const auto write = [](std::byte* to, auto value) { std::memcpy(to, &value, sizeof(value)); };
   Check("a video that shows nothing", !Doom::ReadVideoFrame(video.data(), frame.data()));
   write(video.data() + 0x38, bink.data());
   Check("one without a frame yet", !Doom::ReadVideoFrame(video.data(), frame.data()));
   write(frame.data() + 8, image.data());
   write(image.data() + 0xE0, uint64_t(77));
   write(bink.data() + 0x90, 1.f);
   const auto full = Doom::ReadVideoFrame(video.data(), frame.data());
   write(bink.data() + 0x90, 1.16412f);
   const auto limited = Doom::ReadVideoFrame(video.data(), frame.data());
   Check("a video's range, and its image", full && full->full_range && full->luma_plane == 77 && limited && !limited->full_range);
}

void CheckTrap()
{
   using Doom::ScaleError;
   const auto check = [](uint32_t hash, Doom::float4 value) {
      const Doom::PostProgram* program = Doom::FindPostProgram(hash);
      return program ? Doom::CheckConstant(*program, value) : std::optional(ScaleError::UnknownProgram);
   };
   constexpr Doom::float4 HALF = {0.5f, 0.5f, 2.f, 2.f}, FULL = {1.f, 1.f, 1.f, 1.f};
   Check("trap: an unknown program", check(0x12345678, FULL) == ScaleError::UnknownProgram);
   Check("trap: a scaled tonemap, of both sets, and not a full one", check(0xF600527E, HALF) == ScaleError::ScaledConstant && check(0xA45A133F, HALF) == ScaleError::ScaledConstant && !check(0xF600527E, FULL));
   Check("trap: the flares' grime and the depth's rebuild read the scene, and only they", !check(0x35461C04, HALF) && !check(0x1F146986, HALF) && !check(0xE0A42EF7, HALF) && check(0x35461C04, FULL) == ScaleError::FullConstant && Doom::FindPostProgram(0xE0A42EF7)->reads_scene && !Doom::FindPostProgram(0x1B4E9FF4)->reads_scene);
   Check("trap: a downsample of a scaled source", check(0x86BBF22B, {0.f, 1.f, 0.f, 0.f}) == ScaleError::ScaledConstant && !check(0x86BBF22B, {2.f, 0.f, 0.f, 0.f}));
   Check("trap: a motion blur that stops at the scene's edge", check(0x2AB648CD, {0.49987f, 0.49977f, 0.f, 0.f}) == ScaleError::ScaledConstant && !check(0x2AB648CD, {0.99987f, 0.99977f, 0.f, 0.f}));
   Check("trap: flares have no constant to check", !check(0x30C5EB9F, HALF));

   constexpr Doom::float2 F = {0.5f, 0.5f}, ODD = {85.f / 128.f, 85.f / 128.f};
   Check("trap: the scaled part, rounded either way, and not the whole or another part", Doom::IsScaledArea({1920, 1080}, {3840, 2160}, F) && Doom::IsScaledArea({319, 180}, {960, 540}, {0.333f, 0.333f}) && Doom::IsScaledArea({638, 359}, {960, 540}, ODD) && !Doom::IsScaledArea({3840, 2160}, {3840, 2160}, F) && !Doom::IsScaledArea({960, 540}, {3840, 2160}, F) && !Doom::IsScaledArea({1920, 2160}, {3840, 2160}, F));
   Check("trap: a dispatch's groups", Doom::IsScaledArea({240, 135}, {3840, 2160}, F, 8) && !Doom::IsScaledArea({480, 270}, {3840, 2160}, F, 8) && !Doom::IsScaledArea({1, 1}, {2, 2}, F) && !Doom::IsScaledArea({2, 2}, {16, 16}, {0.667f, 0.667f}, 8));

   const Doom::HistoryReader* reader = Doom::FindHistoryReader(0x197DD448);
   Check("trap: the readers of the last frame", reader && reader->binding == 19 && !Doom::FindHistoryReader(0xF600527E));
   Doom::ScaleTrap trap;
   Check("trap: once per shader and reason", trap.Add(1, ScaleError::ScaledArea) && !trap.Add(1, ScaleError::ScaledArea) && trap.Add(1, ScaleError::ScaledImage) && trap.Add(2, ScaleError::ScaledArea));
}

// ---- The engine's calls, made up ----

struct Calls
{
   int frames = 0, luma_frames = 0;
   std::byte* frame_data = nullptr;
   bool can_upscale = false;
   std::optional<uint32_t> phase;
   bool upscales = false; // What Luma's callback does in the TAA
   std::array<bool, 6> flags = {};
} calls;

void CheckCalls()
{
   Doom::hooks = {.frame = [](void*) { calls.frames += calls.luma_frames == calls.frames + 1; },
      .taa =
         [](std::byte* frame_data, std::byte*) {
            calls.frame_data = frame_data;
            calls.can_upscale = Doom::post_process.can_upscale;
            calls.phase = Doom::post_process.phase;
            Doom::post_process.upscaled = calls.upscales;
         },
      .downsample = [](void*, void*, void*, void*, bool a, bool b, bool c, bool d, bool e, bool f) { calls.flags = {a, b, c, d, e, f}; },
      .on_frame = [] { calls.luma_frames++; }};
   Doom::OnFrame(nullptr);
   static int start_order = 0;
   Doom::frame_start = {.engine = [](float time_scale, bool sync, float ms) { start_order = start_order * 10 + 1; return uint64_t(sync ? time_scale * ms : 0.f); }, .luma = [] { start_order = start_order * 10 + 2; }};
   Check("the frame's start: the engine's own limit, then Luma's wait, and what the engine's returned", Doom::OnFrameStart(4.f, true, 1.5f) == 6 && start_order == 12);
   Check("Luma's frame, then the engine's", calls.frames == 1 && calls.luma_frames == 1);

   std::array<std::byte, 0x200> frame_data = {};
   std::array<std::byte, 0x840> frame_view = {};
   std::array<std::byte, 0x100> view = {};
   const std::byte* pointer = frame_view.data();
   std::memcpy(frame_data.data() + 0x28, &pointer, sizeof(pointer));
   frame_view[0x832] = std::byte{29};
   const auto run = [&](bool upscales, int32_t mode, bool asynchronous) {
      constexpr Doom::float2 HALF = {0.5f, 0.5f};
      std::memcpy(frame_data.data() + 0x1C0, &HALF, sizeof(HALF));
      std::memcpy(view.data() + 0xA4, &mode, sizeof(mode));
      frame_data[8] = std::byte{asynchronous};
      calls.upscales = upscales;
      Doom::OnTaa(frame_data.data(), view.data());
      Doom::float2 fraction;
      std::memcpy(&fraction, frame_data.data() + 0x1C0, sizeof(fraction));
      return fraction.x == 1.f && fraction.y == 1.f;
   };
   const auto downsample = [] {
      Doom::OnDownsample(nullptr, nullptr, nullptr, nullptr, true, true, true, false, true, false);
      return calls.flags[0] && calls.flags[1];
   };
   const auto keeps_rest = [] { return calls.flags[2] && !calls.flags[3] && calls.flags[4] && !calls.flags[5]; };
   Check("the game's TAA: its fraction and downsamples stay scaled", !run(false, 6, false) && downsample() && keeps_rest() && calls.can_upscale && !Doom::post_process.can_upscale);
   Check("the engine's phase, in the modes with jitter", calls.phase == 29u && (run(false, 5, false), !calls.phase) && (run(false, 9, false), calls.phase == 29u) && (run(false, 10, false), !calls.phase));
   Check("an upscaled one: what follows is the output's size", run(true, 6, false) && !downsample() && keeps_rest());
   Doom::post_process.upscaled = false; // The tonemap's callback
   Check("a downsample after the tonemap, or in the next frame before the TAA: the engine's", downsample());
   run(true, 6, false);
   Check("the next frame's TAA starts over", !run(false, 6, false) && downsample());
   run(false, 6, true);
   Check("no upscaling in an asynchronous post process", !calls.can_upscale);
}

void CheckVariables()
{
   constexpr size_t SIZE = 0xA0;
   constexpr std::array<const char*, 10> NAMES = {"r_asyncPostProcess", "other", "vt_feedbackLodBias", "r_antialiasing", "vt_lodBias", "rs_enable", "rs_forceFractionY", "r_taaNegativeLodBiasVT", "rs_forceFractionX", "r_queryThreshold"};
   static std::array<std::array<std::byte, SIZE>, NAMES.size()> objects = {};
   for (size_t i = 0; i < NAMES.size(); i++)
   {
      std::byte* next = i + 1 < NAMES.size() ? objects[i + 1].data() : nullptr;
      std::memcpy(objects[i].data() + 0x50, &NAMES[i], sizeof(char*));
      std::memcpy(objects[i].data() + 0x90, &next, sizeof(next));
   }
   const std::byte* list = objects[0].data();
   const Doom::Engine engine = {.cvars = &list, .set_cvar = [](void* cvar, const char* value, bool force) {
                                   const float number = force ? std::strtof(value, nullptr) : -9.f;
                                   const auto integer = int32_t(number);
                                   std::memcpy(static_cast<std::byte*>(cvar) + 0x30, &integer, sizeof(integer));
                                   std::memcpy(static_cast<std::byte*>(cvar) + 0x34, &number, sizeof(number));
                                }};
   Doom::CVars cvars;
   bool passed = cvars.Find(engine);
   const float third = std::nextafter(2.f / 3.f, 1.f);
   for (size_t i = 0; passed && i < Doom::CVAR_COUNT; i++)
   {
      const auto cvar = Doom::CVar(i);
      const bool integer = cvar == Doom::CVar::ScaleEnable || cvar == Doom::CVar::NegativeVtBias || cvar == Doom::CVar::AsyncPostProcess || cvar == Doom::CVar::QueryThreshold;
      const float value = integer ? float(i + 2) : third + float(i);
      cvars.Set(cvar, value);
      passed &= cvars.Get(cvar) == value;
   }
   float x;
   std::memcpy(&x, objects[8].data() + 0x34, sizeof(x));
   constexpr int32_t TSSAA = 6;
   std::memcpy(objects[3].data() + 0x30, &TSSAA, sizeof(TSSAA));
   Check("the variables by their names, exact through the engine's text", passed && x == third + float(Doom::CVar::ScaleX) && cvars.GetAntiAliasing() == TSSAA);
   objects[8] = {};
   Check("not found with one missing", !Doom::CVars().Find(engine));
}

// The engine's loop for the locked pages, run from a copy on made up lists: 8192 pages fit
void CheckLockedPages(HMODULE module)
{
   constexpr size_t ROOM = 8192, SIZE = Doom::Patterns::LOCKED_PAGES.size();
   constexpr uint64_t UNTOUCHED = 0xABABABABABABABABull;
   using List = std::vector<uint64_t>; // The count, 5 unknown, the pages
   constexpr size_t HEADER = 6;
   std::byte* const site = Doom::FindOnly(Doom::Patterns::LOCKED_PAGES, module);
   Check("the locked pages' loop where it is", site == reinterpret_cast<std::byte*>(module) + 0x17E3567);
   if (!site)
      return;
   auto* const code = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
   constexpr uint8_t ENTER[] = {0x53, 0x57, 0x41, 0x56, 0x48, 0x8B, 0xD9, 0x33, 0xFF, 0x41, 0xBE, 0x30, 0x00, 0x00, 0x00}; // push rbx, rdi, r14; mov rbx, rcx; xor edi, edi; mov r14d, 0x30
   constexpr uint8_t LEAVE[] = {0x41, 0x5E, 0x5F, 0x5B, 0xC3};
   const auto add = [&](size_t asked, size_t locked, uint32_t target_index) {
      std::memcpy(code, ENTER, sizeof(ENTER));
      std::memcpy(code + sizeof(ENTER), site, SIZE);
      std::memcpy(code + sizeof(ENTER) + SIZE, LEAVE, sizeof(LEAVE));
      FlushInstructionCache(GetCurrentProcess(), code, 4096);
      std::array<List, 4> lists; // Two targets, two sources
      lists.fill(List(HEADER + ROOM * 2, UNTOUCHED));
      List& target = lists[target_index];
      List& source = lists[3 - target_index];
      target[0] = asked;
      source[0] = locked;
      for (size_t i = 0; i < asked; i++)
         target[HEADER + i] = i;
      for (size_t i = 0; i < locked; i++)
         source[HEADER + i] = 100000 + i;
      std::vector<std::byte> textures(0x20A00);
      const uint32_t source_index = 1 - target_index;
      const std::array<uint64_t*, 2> targets = {lists[0].data(), lists[1].data()}, sources = {lists[2].data(), lists[3].data()};
      std::memcpy(textures.data() + 0x209A0, &target_index, sizeof(target_index));
      std::memcpy(textures.data() + 0x209A8, targets.data(), sizeof(targets));
      std::memcpy(textures.data() + 0x209B8, &source_index, sizeof(source_index));
      std::memcpy(textures.data() + 0x209C0, sources.data(), sizeof(sources));
      reinterpret_cast<void (*)(void*)>(code)(textures.data());
      return target;
   };
   const auto is = [](const List& list, size_t asked, size_t added) {
      bool same = list[0] == asked + added;
      for (size_t i = HEADER; i < list.size(); i++)
      {
         const size_t page = i - HEADER;
         same &= list[i] == (page < asked ? page : page < asked + added ? 100000 + page - asked
                                                                        : UNTOUCHED);
      }
      return same;
   };
   const List few = add(3375, 3058, 0), none = add(5, 0, 1), only = add(0, 7, 1);
   Check("the vanilla loop writes over the end: 5692 + 3058 pages", is(add(5692, 3058, 1), 5692, 3058));
   Check("limited, once", Doom::LimitLockedPages(module) && !Doom::LimitLockedPages(module));
   Check("the same as the vanilla one where they fit", is(few, 3375, 3058) && add(3375, 3058, 0) == few && add(5, 0, 1) == none && add(0, 7, 1) == only);
   Check("the rest is left out where they don't", is(add(5692, 3058, 1), 5692, 2500) && is(add(8176, 3058, 0), 8176, 16) && is(add(ROOM, 1, 0), ROOM, 0) && is(add(ROOM - 1, 1, 0), ROOM - 1, 1));
   VirtualFree(code, 0, MEM_RELEASE);
}

// The engine's two stores of a view's scale, run from a copy
void CheckFlares(HMODULE module)
{
   constexpr size_t SIZE = 22;
   std::byte* const stores = reinterpret_cast<std::byte*>(module) + 0x17B82B3;
   const std::byte* const site = Doom::FindOnly(Doom::Patterns::VIEW_SCALE, module);
   Check("the view's scale where it is", site && site + Doom::Patterns::VIEW_SCALE_STORES == stores);
   auto* const code = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
   // push rsi; sub rsp, 0x50; xmm6 to 8 saved; mov rsi, rcx; xmm6 to 8 = xmm1 to 3
   constexpr uint8_t ENTER[] = {0x56, 0x48, 0x83, 0xEC, 0x50, 0x0F, 0x11, 0x34, 0x24, 0x0F, 0x11, 0x7C, 0x24, 0x10, 0x44, 0x0F, 0x11, 0x44, 0x24, 0x20, 0x48, 0x8B, 0xF1, 0x0F, 0x28, 0xF1, 0x0F, 0x28, 0xFA, 0x44, 0x0F, 0x28, 0xC3};
   constexpr uint8_t LEAVE[] = {0x0F, 0x10, 0x34, 0x24, 0x0F, 0x10, 0x7C, 0x24, 0x10, 0x44, 0x0F, 0x10, 0x44, 0x24, 0x20, 0x48, 0x83, 0xC4, 0x50, 0x5E, 0xC3};
   const auto store = [&] {
      std::memcpy(code, ENTER, sizeof(ENTER));
      std::memcpy(code + sizeof(ENTER), stores, SIZE);
      std::memcpy(code + sizeof(ENTER) + SIZE, LEAVE, sizeof(LEAVE));
      FlushInstructionCache(GetCurrentProcess(), code, 4096);
      std::vector<std::byte> view(0x1600);
      reinterpret_cast<void (*)(void*, float, float, float)>(code)(view.data(), 1.f, 0.5f, 0.625f);
      std::array<float, 4> scale; // With what is next to it
      std::memcpy(scale.data(), view.data() + 0x15DC, sizeof(scale));
      return scale;
   };
   const bool scaled = store() == std::array{0.f, 0.5f, 0.625f, 0.f};
   const bool fixed = Doom::FixFlareVisibility(module) && !Doom::FixFlareVisibility(module);
   Check("the flares' area: the vanilla scale, then 1, once", scaled && fixed && store() == std::array{0.f, 1.f, 1.f, 0.f});
   VirtualFree(code, 0, MEM_RELEASE);
}

// Only mapped: none of its code runs, but for the copies of CheckLockedPages and CheckFlares
void CheckExecutable(const wchar_t* path)
{
   using Luma::System::Memory::PatchMemory;
   const HMODULE module = LoadLibraryExW(path, nullptr, DONT_RESOLVE_DLL_REFERENCES);
   auto* base = reinterpret_cast<std::byte*>(module);
   CheckLockedPages(module);
   CheckFlares(module);
   // By the only pointer to it, in the class's table
   const std::byte* get_video_frame;
   std::memcpy(&get_video_frame, base + 0x2883278, sizeof(get_video_frame));
   Check("what gives a video's frame", get_video_frame == base + 0x17EF220 && Doom::FindGetVideoFrame(module) == get_video_frame);
   const auto engine = Doom::FindEngine(module);
   Check("the engine's code in the game's executable", engine.has_value());
   if (!engine)
   {
      std::printf("     not found: %s\n", std::string(engine.error()).c_str());
      return;
   }
   const bool sites = engine->frame_call == base + 0x1558A8A && engine->phase_mask == base + 0x1558AAA && engine->taa_call == base + 0x186A419 && engine->downsample_calls[0] == base + 0x186A504 &&
      engine->downsample_calls[1] == base + 0x186732B && engine->downsample_calls[2] == base + 0x18677B4;
   Check("where it is, with the vanilla mask", sites && *engine->phase_mask == Doom::VANILLA_PHASE_MASK);
   Check("its variables", reinterpret_cast<const std::byte*>(engine->cvars) == base + 0x581B750 && reinterpret_cast<const std::byte*>(engine->set_cvar) == base + 0x295780);

   // One byte in each part that Luma relies on
   constexpr uint32_t RELIED_ON[] = {0x1558A83, 0x1558AAA, 0x1558A8B, 0x17E7AE0, 0x186A40A, 0x186A41A, 0x186B160, 0x186A419 - 0x8B, 0x186B160 + 0xCC, 0x186B160 + 0xF2, 0x186B160 + 0x132, 0x186B160 + 0x180, 0x186B160 + 0x19F, 0x186A4CE, 0x186A505, 0x1867309, 0x186732C,
      0x1867795, 0x18677B5, 0x1868920, 0x2948E9, 0x2948EC, 0x295780};
   bool refused = true;
   for (const uint32_t rva : RELIED_ON)
   {
      const std::byte vanilla = base[rva], changed = vanilla ^ std::byte{1};
      PatchMemory(base + rva, &changed, 1);
      const bool found = Doom::FindEngine(module).has_value();
      if (found)
         std::printf("     found with 0x%X changed\n", rva);
      refused &= !found;
      PatchMemory(base + rva, &vanilla, 1);
   }
   Check("refused with any of 23 bytes changed", refused && Doom::FindEngine(module));

   std::byte* const frame_start = Doom::FindFrameStart(module);
   Check("the frame's start, before the input", frame_start == base + 0x159DABB && Doom::FollowOffset(frame_start + 1) == base + 0x15A23A0);
   bool start_refused = true;
   for (const uint32_t rva : {0x159DAA1, 0x159DABB, 0x159DABC, 0x159DAC0, 0x15A23A0, 0x15A23C4})
   {
      const std::byte vanilla = base[rva], changed = vanilla ^ std::byte{1};
      PatchMemory(base + rva, &changed, 1);
      start_refused &= !Doom::FindFrameStart(module);
      PatchMemory(base + rva, &vanilla, 1);
   }
   Check("refused with any of its 6 bytes changed, the rest isn't", start_refused && Doom::FindEngine(module));
   if (frame_start && Doom::InstallFrameStart(frame_start, [] {}))
   {
      const void* destination; // After the stub's jmp [rip]
      std::memcpy(&destination, Doom::FollowOffset(frame_start + 1) + 6, sizeof(destination));
      Check("its call goes to Luma's, and Luma's to the engine's", destination == reinterpret_cast<const void*>(&Doom::OnFrameStart) && reinterpret_cast<std::byte*>(Doom::frame_start.engine) == base + 0x15A23A0);
   }
   else
      Check("its call is replaced", false);

   const auto read_calls = [&](const Doom::Engine& code) {
      std::array<std::byte*, 5> targets = {Doom::FollowOffset(code.frame_call + 1), Doom::FollowOffset(code.taa_call + 1)};
      for (size_t i = 0; i < code.downsample_calls.size(); i++)
         targets[i + 2] = Doom::FollowOffset(code.downsample_calls[i] + 1);
      return targets;
   };
   const auto vanilla_calls = read_calls(*engine);
   Doom::Engine broken = *engine;
   broken.frame_call++; // Not a call
   Check("a call that can't be replaced: none is", !Doom::Install(broken, nullptr) && read_calls(*engine) == vanilla_calls);
   const bool installed = Doom::Install(*engine, [] {});
   bool replaced = true;
   const auto calls_now = read_calls(*engine);
   const std::array<const void*, 5> expected = {reinterpret_cast<const void*>(&Doom::OnFrame), reinterpret_cast<const void*>(&Doom::OnTaa), reinterpret_cast<const void*>(&Doom::OnDownsample), reinterpret_cast<const void*>(&Doom::OnDownsample), reinterpret_cast<const void*>(&Doom::OnDownsample)};
   for (size_t i = 0; i < calls_now.size(); i++)
   {
      const void* destination; // After the stub's jmp [rip]
      std::memcpy(&destination, calls_now[i] + 6, sizeof(destination));
      replaced &= destination == expected[i];
   }
   Check("the 5 calls go to Luma's, and Luma's to the engine's", installed && replaced && reinterpret_cast<std::byte*>(Doom::hooks.frame) == base + 0x17E7AE0 && reinterpret_cast<std::byte*>(Doom::hooks.taa) == base + 0x186B160 && reinterpret_cast<std::byte*>(Doom::hooks.downsample) == base + 0x1868920);
   Check("a second time finds nothing to change", !Doom::FindEngine(module));
   const bool changed = Doom::SetJitterPhases(*engine, 32) && *engine->phase_mask == std::byte{31} && Doom::SetJitterPhases(*engine, 16) && *engine->phase_mask == std::byte{15};
   Check("the phase count, and the vanilla one again", changed && Doom::SetJitterPhases(*engine, 8) && *engine->phase_mask == Doom::VANILLA_PHASE_MASK);
}
} // namespace

int wmain(int count, wchar_t** arguments)
{
   CheckSizes();
   CheckPhases();
   CheckControl();
   CheckConstants();
   CheckTrap();
   CheckCalls();
   CheckVariables();
   CheckVideos();
   Check("no engine in another executable", !Doom::FindEngine() && !Doom::FindFrameStart());
   if (count > 1)
      CheckExecutable(arguments[1]);
   return failures;
}
