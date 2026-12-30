// Wolfenstein II's scene below 100%: the sizes, the jitter's phases, what Luma writes to the engine's variables and gives back (ResolutionScale.hpp),
// and the engine's code that it changes (Engine.hpp), on made up memory and, given its path, in the game's unpacked executable.
// Built and run by Check.py. Exit code: the failures.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "AdaptiveScale.hpp"
#include "Engine.hpp"
#include "ResolutionScale.hpp"
#include "TaaInputs.hpp"

namespace {
using Wolfenstein2::float2;
using Wolfenstein2::float4;
using Wolfenstein2::uint2;

int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

void CheckSizes()
{
   bool whole = true;
   for (uint32_t step = 0; step <= 200; step++) // From 50 to 100%, a quarter of a percent each
   {
      const float ratio = Wolfenstein2::MIN_RENDER_SCALE + float(step) / 400.f;
      for (const uint32_t size : {1280u, 1366u, 1600u, 1680u, 1920u, 2560u, 3440u, 3840u, 5120u, 7680u, 720u, 768u, 800u, 900u, 1024u, 1050u, 1080u, 1200u, 1440u, 2160u, 2880u, 4320u})
      {
         const float fraction = Wolfenstein2::FindFraction(size, ratio);
         const uint32_t scene = Wolfenstein2::GetSceneSize({size, size}, {fraction, fraction}).x;
         whole &= float(scene) == std::ceil(float(size) * fraction) || (size == 1366 && ratio > 0.6f && ratio < 0.66f);
         whole &= std::abs(float(scene) - float(size) * ratio) < 12.f;
      }
   }
   Check("the scene, rounded down, and the dispatches, rounded up, are the same size from 50 to 100% of the displays', but for 1366 at 60 to 66%", whole);
   const auto is = [](float ratio, uint32_t x, uint32_t y) {
      const uint2 size = Wolfenstein2::GetSceneSize({3840, 2160}, Wolfenstein2::FindFractions({3840, 2160}, ratio));
      return size.x == x && size.y == y;
   };
   Check("of 3840x2160: all of it, 2560x1440 and 1920x1080", is(1.f, 3840, 2160) && is(2.f / 3.f, 2560, 1440) && is(0.5f, 1920, 1080));
   const auto get_phases = Wolfenstein2::GetScaledJitterPhases;
   Check("8, 16, 32 and 32 phases at 100, 67, 58 and 50%", get_phases(1.f) == 8 && get_phases(2.f / 3.f) == 16 && get_phases(0.58f) == 32 && get_phases(0.5f) == 32 && get_phases(0.1f) == 32 && get_phases(2.f) == 8);
}

// The game's weights: a Gaussian around the pixel's sample, whose y is up
Wolfenstein2::TaaView GetView(uint32_t phase)
{
   const float2 jitter = Wolfenstein2::GetJitter(phase);
   std::array<float, 9> kernel;
   for (int i = 0; i < 9; i++)
   {
      const float x = float(i % 3 - 1) - jitter.x, y = float(i / 3 - 1) + jitter.y;
      kernel[i] = std::exp(-1.1f * (x * x + y * y));
   }
   Wolfenstein2::TaaView view = {};
   view.filter_weights_3_4 = {{{kernel[0], kernel[1], kernel[2], kernel[3]}, {kernel[4], kernel[5], kernel[6], kernel[7]}}};
   return view;
}

void CheckPhases()
{
   bool known = true, alone = true;
   for (uint32_t phase = 0; phase < 32; phase++)
   {
      known &= Wolfenstein2::FindJitterPhase(GetView(phase), phase) == phase;
      alone &= phase >= 8 || Wolfenstein2::FindJitterPhase(GetView(phase)) == phase;
   }
   Check("the engine's phase, all 32 of them, and the first 8 without it", known && alone);
   Check("none for the engine's phase of another frame", !Wolfenstein2::FindJitterPhase(GetView(20), 21) && !Wolfenstein2::FindJitterPhase(GetView(20)));
   Check("the constants' phase over the engine's", Wolfenstein2::FindJitterPhase(GetView(3), 20) == 3u);
}

struct Access
{
   std::array<float, Wolfenstein2::CVAR_COUNT> values = {1.f, 1.f, 0.f, 0.f, 2560.f, 4.f, 125.f, 115.f}; // The game's defaults, with the shading rate on
   Wolfenstein2::CVar refused = Wolfenstein2::CVar::Count;
   int writes = 0;
   bool modified = false; // r_antialiasing or r_taaNegativeLodBiasVT, since the engine looked

   // The engine's own code, once after one of them changed, with TSSAA
   void Latch()
   {
      if (std::exchange(modified, false))
         values[size_t(Wolfenstein2::CVar::VtBias)] = -1.f;
   }

   float& operator[](Wolfenstein2::CVar cvar) { return values[size_t(cvar)]; }

   float Get(Wolfenstein2::CVar cvar) const { return values[size_t(cvar)]; }

   void Set(Wolfenstein2::CVar cvar, float value)
   {
      writes++;
      if (cvar != refused)
         values[size_t(cvar)] = value;
   }
};

void CheckControl()
{
   using enum Wolfenstein2::CVar;
   using Values = std::array<float, Wolfenstein2::CVAR_COUNT>;
   const auto half = Wolfenstein2::GetWanted({.fraction = {0.5f, 0.5f}, .ratio_bias = -1.f, .mip_bias = -2.f, .decal_fade = {125.f, 115.f}, .query_threshold = 4.f});
   const auto native = Wolfenstein2::GetWanted({.mip_bias = -1.f});
   const Access vanilla;
   Access engine;
   Wolfenstein2::ScaleControl control;
   Check("nothing is written without an upscaler", control.Update(engine, {}) && engine.writes == 0);
   const bool updated = control.Update(engine, half);
   Check("at 50%: no asynchronous post process and shading rates, the biases, the small light cells, half the decals' pixels, a quarter of the queries'", updated && engine.values == Values{0.f, 0.f, -2.f + Wolfenstein2::OWN_BIAS, -1.f, Wolfenstein2::ANY_WIDTH, 1.f, 62.5f, 57.5f});
   Check("the decals' own pixels while Luma's stand in for them", control.GetOwn(engine, DecalFadeStart) == 125.f && control.GetOwn(engine, DecalFadeEnd) == 115.f && Wolfenstein2::ScaleControl().GetOwn(vanilla, DecalFadeEnd) == 115.f);
   engine.writes = 0;
   Check("nothing is written while nothing changes", control.Update(engine, half) && engine.writes == 0);
   auto adaptive = native;
   adaptive[size_t(AsyncPostProcess)] = adaptive[size_t(ShadingRate)] = 0.f;
   adaptive[size_t(LightVolumeWidth)] = Wolfenstein2::ANY_WIDTH;
   Check("an adaptive 100% is as a scaled frame", Wolfenstein2::GetWanted({.mip_bias = -1.f, .adaptive = true}) == adaptive);
   Check("at 100%: the engine's own again, the upscaler's bias stays", control.Update(engine, native) && engine.values == Values{1.f, 1.f, -1.f + Wolfenstein2::OWN_BIAS, 0.f, 2560.f, 4.f, 125.f, 115.f});
   const auto get_pixels = [](float own, float ratio) { return *Wolfenstein2::GetWanted({.fraction = {ratio, ratio}, .query_threshold = own})[size_t(QueryThreshold)]; };
   Check("the queries' pixels: whole, one at least, never above the engine's own", get_pixels(4.f, 0.67f) == 2.f && get_pixels(4.f, 0.95f) == 4.f && get_pixels(16.f, 0.5f) == 4.f && get_pixels(1.f, 0.5f) == 1.f && get_pixels(0.f, 0.5f) == 0.f);
   const bool ended = control.Update(engine, {});
   engine.Latch();
   Check("without the upscaler: all as before, in the engine's next frame too", ended && engine.values == vanilla.values);

   control.Update(engine, half);
   control.Update(engine, half);
   engine[ShadingRate] = 2.f; // The game's menu
   control.Update(engine, half);
   const bool kept = engine[ShadingRate] == 0.f;
   control.Update(engine, {});
   Check("what the menu wrote meanwhile comes back", kept && engine[ShadingRate] == 2.f);

   bool kept_bias = true;
   for (const auto& wanted : {half, native}) // At 100% Luma's bias is as large as the engine's
   {
      Access switched;
      Wolfenstein2::ScaleControl other;
      other.Update(switched, wanted);
      switched.modified = true; // Another anti-aliasing and back
      switched.Latch();
      kept_bias &= other.Update(switched, wanted) && switched[VtBias] == wanted[size_t(VtBias)] && other.Update(switched, {}) && switched[VtBias] == -1.f;
   }
   Check("the bias that the engine wrote meanwhile: Luma's over it, then it comes back", kept_bias);

   bool restored = true;
   for (size_t i = 0; i < Wolfenstein2::CVAR_COUNT; i++)
   {
      Access stubborn;
      stubborn.refused = Wolfenstein2::CVar(i);
      Wolfenstein2::ScaleControl other;
      const bool first = other.Update(stubborn, half), second = other.Update(stubborn, half);
      restored &= (!first || !second) && stubborn.values == vanilla.values;
   }
   Check("a variable that the engine doesn't take: refused, all as before", restored);

   // Frame generation's, which needs no scale
   Wolfenstein2::WantedCVars synchronous;
   synchronous[size_t(AsyncPostProcess)] = 0.f;
   Access generating;
   Wolfenstein2::ScaleControl third;
   const Values without_async = {0.f, 1.f, 0.f, 0.f, 2560.f, 4.f, 125.f, 115.f};
   bool stays = third.Update(generating, synchronous) && generating.values == without_async;
   generating.refused = VtFeedbackBias;
   stays &= !third.Update(generating, half) && third.Update(generating, synchronous) && generating.values == without_async;
   Check("without a scale, or after a refused one: only no asynchronous post process", stays);
   Check("and the player's after it", third.Update(generating, {}) && generating.values == vanilla.values);
}

// ---- The adaptive scale, against a made up GPU ----

struct Load
{
   float fixed_ms = 2.f; // In the engine's GPU time, whatever the scale
   float scene_ms = 7.f; // At 100%
   float rest_ms = 2.f; // What the engine doesn't count
   float cpu_ms = 0.f;
   float limit_ms = 0.f; // Of the frame rate
};

struct Run
{
   float ratio = 1.f; // The last one
   float frame_ms = 0.f;
   int changes = 0; // In the last half
};

// The GPU time is two frames old, now and then 0, and both have noise
Run RunAdaptive(Wolfenstein2::AdaptiveScale& scale, const Load& load, const Wolfenstein2::AdaptiveLimits& limits, int frames = 1200)
{
   Run run;
   std::array<float, 3> times = {};
   float ratio = scale.Update(0.f, 1000.f, limits);
   uint32_t random = 1;
   for (int frame = 0; frame < frames; frame++)
   {
      random = random * 1664525u + 1013904223u;
      const float noise = 1.f + (float(random >> 16) / 65536.f - 0.5f) * 0.06f;
      times[frame % 3] = (load.fixed_ms + load.scene_ms * ratio * ratio) * noise;
      run.frame_ms = std::max({times[frame % 3] + load.rest_ms, load.cpu_ms, load.limit_ms}) * (frame % 97 == 0 ? 2.f : 1.f); // A hitch
      const float gpu_ms = frame < 2 || frame % 11 == 0 ? 0.f : times[(frame + 1) % 3];
      const float next = scale.Update(gpu_ms, run.frame_ms, limits);
      run.changes += frame >= frames / 2 && next != ratio;
      ratio = next;
   }
   run.ratio = ratio;
   run.frame_ms = std::max({load.fixed_ms + load.scene_ms * ratio * ratio + load.rest_ms, load.cpu_ms, load.limit_ms});
   return run;
}

// Frames from a sudden load to the first change, or `most_frames` without one. The load lasts `slow_frames`.
int FindReaction(int calm_frames, float slow_scene_ms, int slow_frames, int most_frames)
{
   constexpr Load LOAD;
   constexpr Wolfenstein2::AdaptiveLimits LIMITS;
   Wolfenstein2::AdaptiveScale scale;
   std::array<float, 3> times = {};
   for (int frame = 0; frame < calm_frames + most_frames; frame++)
   {
      const bool slow = frame >= calm_frames && frame < calm_frames + slow_frames;
      times[frame % 3] = LOAD.fixed_ms + (slow ? slow_scene_ms : LOAD.scene_ms);
      const float gpu_ms = frame < 2 || frame % 11 == 0 ? 0.f : times[(frame + 1) % 3];
      if (scale.Update(gpu_ms, times[frame % 3] + LOAD.rest_ms, LIMITS) != 1.f)
         return frame - calm_frames;
   }
   return most_frames;
}

void CheckAdaptive()
{
   using Wolfenstein2::AdaptiveScale;
   const auto run = [](const Load& load, float fps, float min_ratio = 0.5f) {
      AdaptiveScale scale;
      return RunAdaptive(scale, load, {.target_ms = 1000.f / fps, .min_ratio = min_ratio}, 12000);
   };
   const Run light = run({}, 60.f);
   Check("a light frame stays at 100%", light.ratio == 1.f && light.changes == 0);
   bool holds = true, fills = true, still = true;
   for (const float fps : {60.f, 90.f, 120.f, 144.f})
   {
      for (float scene_ms = 3.f; scene_ms < 30.f; scene_ms *= 1.15f)
      {
         const Load load = {.scene_ms = scene_ms};
         const float target_ms = 1000.f / fps;
         const Run result = run(load, fps);
         still &= result.changes <= 2;
         if (result.changes > 2)
            std::printf("     %.0f fps, %.1f ms of scene: %d changes, at %.3f\n", fps, scene_ms, result.changes, result.ratio);
         holds &= result.ratio == 0.5f || result.frame_ms <= target_ms;
         // Two steps higher it would be too slow
         const float higher = result.ratio + 0.075f;
         fills &= result.ratio == 1.f || higher > 1.f || load.fixed_ms + load.rest_ms + scene_ms * higher * higher > target_ms * 0.93f;
      }
   }
   Check("the target is held where 50% can, at 60 to 144 fps", holds);
   Check("with no more pixels lost than that takes", fills);
   Check("and hardly a change once it's found: 2 in 6000 frames", still);
   const Run cpu = run({.cpu_ms = 25.f}, 60.f);
   Check("a slow CPU doesn't lower it", cpu.ratio == 1.f && cpu.changes == 0);
   const Run limited = run({.scene_ms = 10.5f, .limit_ms = 1000.f / 60.f}, 60.f);
   Check("nor a frame rate limit at the target", limited.ratio == 1.f && limited.changes == 0);
   Check("never under the minimum", run({.scene_ms = 60.f}, 60.f, 0.7f).ratio == 0.7f);

   AdaptiveScale scale;
   const Wolfenstein2::AdaptiveLimits limits;
   const Run heavy = RunAdaptive(scale, {.scene_ms = 25.f}, limits, 60);
   const Run after = RunAdaptive(scale, {}, limits, 400);
   Check("a heavy scene is met within a second, and a light one gives 100% back", heavy.frame_ms <= limits.target_ms * 1.05f && heavy.ratio < 0.8f && after.ratio == 1.f);
   int slowest = 0;
   bool ignored = true;
   for (int calm_frames = 400; calm_frames < 488; calm_frames++) // Each place in a window, with and without a missing GPU time
   {
      slowest = std::max(slowest, FindReaction(calm_frames, 20.f, 100, 100));
      ignored &= FindReaction(calm_frames, 40.f, 1, 100) == 100 && FindReaction(calm_frames, 40.f, 2, 100) == 100;
   }
   std::printf("     a sudden load: %d frames at most\n", slowest);
   Check("a sudden load lowers it within 5 frames, 2 of them until its GPU time is known", slowest <= 5);
   Check("one or two slow frames don't", ignored);
   Check("another minimum counts at once", scale.Update(5.f, 10.f, {.min_ratio = 1.f}) == 1.f);
   AdaptiveScale without;
   bool unchanged = true;
   for (int frame = 0; frame < 200; frame++)
      unchanged &= without.Update(0.f, 40.f, limits) == 1.f;
   Check("no GPU time: 100%", unchanged);

   Wolfenstein2::HeldRatio held;
   int changes = 0;
   bool near_enough = true;
   float last = 1.f;
   for (int step = 0; step <= 40; step++)
   {
      const float ratio = 1.f - 0.025f * float(step <= 20 ? step : 40 - step);
      const float value = held.Update(ratio);
      near_enough &= std::abs(std::log2(value / ratio)) < 0.2501f;
      changes += value != last;
      last = value;
   }
   Check("the mips' ratio: within a quarter of a level, in few steps", near_enough && changes <= 8);
}

// ---- The same, with loads and limits that change ----

struct Moment
{
   Load load;
   Wolfenstein2::AdaptiveLimits limits;
   float vsync_ms = 0.f; // A frame lasts a multiple of it
   bool has_gpu_time = true;
};

struct Played
{
   std::vector<float> ratios;
   int late = 0; // Frames over the target by 2% and more, in the last half
   int longest_late = 0; // In a row, of all
   int changes = 0; // In the last half
};

// `get_moment(frame)`: what the frame meets. The GPU time as RunAdaptive has it.
template <typename GetMoment>
Played Play(int frames, GetMoment&& get_moment)
{
   Played played;
   Wolfenstein2::AdaptiveScale scale;
   std::array<float, 3> times = {};
   float ratio = 1.f;
   uint32_t random = 1;
   int late_in_a_row = 0;
   for (int frame = 0; frame < frames; frame++)
   {
      const Moment moment = get_moment(frame);
      const Load& load = moment.load;
      random = random * 1664525u + 1013904223u;
      const float noise = 1.f + (float(random >> 16) / 65536.f - 0.5f) * 0.06f;
      times[frame % 3] = (load.fixed_ms + load.scene_ms * ratio * ratio) * noise;
      float frame_ms = std::max({times[frame % 3] + load.rest_ms, load.cpu_ms, load.limit_ms});
      if (moment.vsync_ms > 0.f)
         frame_ms = std::ceil(frame_ms / moment.vsync_ms - 1e-3f) * moment.vsync_ms;
      const bool late = frame_ms > moment.limits.target_ms * 1.02f;
      late_in_a_row = late ? late_in_a_row + 1 : 0;
      played.longest_late = std::max(played.longest_late, late_in_a_row);
      played.late += late && frame >= frames / 2;
      const float gpu_ms = !moment.has_gpu_time || frame < 2 || frame % 11 == 0 ? 0.f : times[(frame + 1) % 3];
      const float next = scale.Update(gpu_ms, frame_ms, moment.limits);
      played.changes += next != ratio && frame >= frames / 2;
      ratio = next;
      played.ratios.push_back(ratio);
   }
   return played;
}

void CheckScenarios()
{
   constexpr int FRAMES = 6000;
   constexpr float FPS_60 = 1000.f / 60.f;
   const auto report = [](const char* name, bool passed, const Played& played) {
      Check(name, passed);
      std::printf("     at %.3f, in the last half %d changes and %d late frames, %d late in a row at most\n", played.ratios.back(), played.changes, played.late, played.longest_late);
   };

   // A frame that misses a refresh waits for the next one: its time tells nothing about the GPU's
   bool holds = true, still = true, fills = true;
   for (const float rest_ms : {1.f, 2.f, 3.f, 4.f, 5.f})
   {
      for (float scene_ms = 6.f; scene_ms < 26.f; scene_ms *= 1.1f)
      {
         const Played played = Play(FRAMES, [&](int) { return Moment{.load = {.scene_ms = scene_ms, .rest_ms = rest_ms}, .vsync_ms = FPS_60}; });
         const bool can = 2.f + scene_ms * 0.25f + rest_ms < FPS_60 * 0.93f;
         const float higher = played.ratios.back() + 0.1f; // Would be too slow
         const bool filled = played.ratios.back() == 1.f || 2.f + scene_ms * higher * higher + rest_ms > FPS_60 * 0.93f;
         if ((can && played.late > FRAMES / 100) || played.changes > 4 || !filled)
            std::printf("     vsync, %.1f ms of scene, %.0f ms of rest: at %.3f, %d changes, %d late\n", scene_ms, rest_ms, played.ratios.back(), played.changes, played.late);
         holds &= !can || played.late <= FRAMES / 100;
         fills &= filled;
         still &= played.changes <= 4;
      }
   }
   Check("with vertical sync: the target is held where 50% can", holds);
   Check("with few pixels lost to it", fills);
   Check("and the scale is found", still);

   // Without it, and more than the engine counts than the controller expects: on time isn't enough, the budget has to be left too
   bool leaves = true;
   fills = still = true;
   for (const float rest_ms : {1.f, 2.f, 3.f, 4.f})
   {
      for (const float target_ms : {FPS_60, 1000.f / 94.f, 1000.f / 120.f})
      {
         if (rest_ms > target_ms * 0.4f) // Half of a frame that the engine doesn't count isn't always found: at the target it looks like a limit
            continue;
         for (float scene_ms = target_ms * 0.4f; scene_ms < target_ms * 1.6f; scene_ms *= 1.05f)
         {
            const Played played = Play(FRAMES, [&](int) { return Moment{.load = {.scene_ms = scene_ms, .rest_ms = rest_ms}, .limits = {.target_ms = target_ms}}; });
            const auto get_part = [&](float ratio) { return (2.f + scene_ms * ratio * ratio + rest_ms) / target_ms; };
            const float ratio = played.ratios.back();
            const bool left = ratio == 0.5f || get_part(ratio) < 0.965f, filled = ratio == 1.f || get_part(ratio + 0.1f) > 0.9f;
            if (!left || !filled || played.changes > 4)
               std::printf("     %.1f ms, %.1f ms of scene, %.0f ms of rest: at %.3f, %.3f of the target, %d changes\n", target_ms, scene_ms, rest_ms, ratio, get_part(ratio), played.changes);
            leaves &= left;
            fills &= filled;
            still &= played.changes <= 4;
         }
      }
   }
   Check("without vertical sync: the budget is left, whatever the engine doesn't count", leaves);
   Check("with few pixels lost to it", fills);
   Check("and the scale is found", still);

   Played played = Play(FRAMES, [](int frame) { return Moment{.load = {.scene_ms = 7.f + 15.f * float(frame) / FRAMES}}; });
   report("a load that grows slowly: never late for longer than two windows", played.longest_late <= 24 && std::ranges::is_sorted(played.ratios, std::greater()), played);
   played = Play(FRAMES, [](int frame) { return Moment{.load = {.scene_ms = 22.f - 15.f * float(frame) / FRAMES}}; });
   report("one that falls slowly: 100% in the end", played.ratios.back() == 1.f && played.late <= FRAMES / 200, played);

   // Fights: a heavy second, a light one, and so on
   for (const int period : {30, 120, 480})
   {
      played = Play(FRAMES, [&](int frame) { return Moment{.load = {.scene_ms = frame / period % 2 == 0 ? 7.f : 20.f}}; });
      const int waves = FRAMES / 2 / (2 * period);
      report(("waves of " + std::to_string(period) + " frames: few changes in each, late only until the scale follows").c_str(), played.changes <= waves * 12 && played.longest_late <= 24, played);
   }

   // The player's settings and other limits, each for a third of the time
   const auto play_thirds = [](const Moment& first, const Moment& second) { return Play(3000, [&](int frame) { return frame / 1000 == 1 ? second : first; }); };
   const auto at = [](const Played& result, int third) { return result.ratios[size_t(third) * 1000 + 999]; };
   const Load medium = {.scene_ms = 12.f};
   played = play_thirds({.load = medium}, {.load = medium, .limits = {.target_ms = 1000.f / 120.f}});
   report("another target, and back: another scale, and the first one again", at(played, 0) > 0.92f && at(played, 1) < 0.65f && std::abs(at(played, 2) - at(played, 0)) < 0.051f, played);
   played = play_thirds({.load = {.scene_ms = 60.f}}, {.load = {.scene_ms = 60.f}, .limits = {.min_ratio = 0.75f}});
   report("another minimum, and back", at(played, 0) == 0.5f && at(played, 1) == 0.75f && at(played, 2) == 0.5f, played);
   played = play_thirds({.load = medium}, {.load = {.scene_ms = 12.f, .cpu_ms = 30.f}});
   report("a slow CPU for a while: the scale isn't lowered for it", at(played, 1) >= at(played, 0) - 0.026f && at(played, 2) >= at(played, 0) - 0.026f, played);
   played = play_thirds({.load = medium}, {.load = medium, .has_gpu_time = false});
   report("no GPU time for a while: the scale stays", std::ranges::adjacent_find(played.ratios.begin() + 1010, played.ratios.begin() + 2000, std::not_equal_to()) == played.ratios.begin() + 2000, played);
   played = play_thirds({.load = medium}, {.load = {.scene_ms = 12.f, .limit_ms = 1000.f / 30.f}});
   report("a limit of 30 fps under the target: the scale isn't lowered for it", at(played, 1) >= at(played, 0) - 0.026f, played);
   for (const float fps : {60.f, 62.f})
   {
      played = play_thirds({.load = medium}, {.load = {.scene_ms = 12.f, .limit_ms = 1000.f / fps}});
      const auto lowered = std::count_if(played.ratios.begin() + 1000, played.ratios.begin() + 2000, [&](float ratio) { return ratio < at(played, 0) - 0.026f; });
      std::printf("     %td of 1000 frames at a lower scale\n", lowered);
      report(("a limit of " + std::to_string(int(fps)) + " fps for a target of 60: the scale is hardly lowered for it").c_str(), lowered <= (fps == 60.f ? 0 : 150) && at(played, 2) >= at(played, 0) - 0.026f, played);
   }
   played = play_thirds({.load = {.scene_ms = 12.f, .rest_ms = 1.f}}, {.load = {.scene_ms = 12.f, .rest_ms = 5.f}});
   report("a heavier upscaler for a while: it's held too", at(played, 1) < at(played, 0) && played.longest_late <= 40 && at(played, 2) > at(played, 1), played);
   played = Play(FRAMES, [](int) { return Moment{.load = {.fixed_ms = 14.f, .scene_ms = 8.f, .rest_ms = 4.f}}; });
   report("a target that no scale holds: the minimum, and it stays there", played.ratios.back() == 0.5f && played.changes == 0, played);

   // Frame generation's limiter: 138 fps on screen, 2 for each rendered one, and a target of 120
   const float rendered_fps = Wolfenstein2::GetRenderedTarget(120.f, 138.f, 2);
   Check("the target: the limiter's rendered frames, or the player's if it's lower or there is no limit", rendered_fps == 69.f && Wolfenstein2::GetRenderedTarget(60.f, 138.f, 2) == 60.f && Wolfenstein2::GetRenderedTarget(120.f, 138.f, 3) == 46.f && Wolfenstein2::GetRenderedTarget(120.f, 0.f, 2) == 120.f);
   for (const float scene_ms : {3.5f, 8.f})
   {
      const auto play_limited = [&](float target_fps) { return Play(FRAMES, [&](int) { return Moment{.load = {.scene_ms = scene_ms, .limit_ms = 1000.f / 69.f}, .limits = {.target_ms = 1000.f / target_fps}}; }); };
      const Played unaware = play_limited(120.f);
      played = play_limited(rendered_fps);
      report("a frame generation limiter: the scale isn't lowered for it, as it would be for the player's target", std::ranges::min(played.ratios) == 1.f && std::ranges::min(unaware.ratios) < 1.f, played);
   }

   // The generator's own work, which the engine doesn't count: 4 ms of 9 with FSR's at 3840x2160 (RTX 4080 SUPER)
   leaves = fills = still = true;
   for (const float rest_ms : {3.f, 4.4f})
   {
      for (const float fps : {112.f, 100.f, 80.f, 69.f})
      {
         for (float scene_ms = 2.f; scene_ms < 14.f; scene_ms *= 1.1f)
         {
            const float target_ms = 1000.f / fps;
            const Load load = {.fixed_ms = 3.7f, .scene_ms = scene_ms, .rest_ms = rest_ms};
            played = Play(FRAMES, [&](int) { return Moment{.load = load, .limits = {.target_ms = target_ms, .generates = true}}; });
            const auto get_part = [&](float ratio) { return (load.fixed_ms + scene_ms * ratio * ratio + rest_ms) / target_ms; };
            const float ratio = played.ratios.back();
            const bool left = ratio == 0.5f || get_part(ratio) < 0.965f, filled = ratio == 1.f || get_part(ratio + 0.1f) > 0.9f;
            if (!left || !filled || played.changes > 4)
               std::printf("     generation at %.0f fps, %.1f ms of scene, %.1f ms of rest: at %.3f, %.3f of the target, %d changes\n", fps, scene_ms, rest_ms, ratio, get_part(ratio), played.changes);
            leaves &= left;
            fills &= filled;
            still &= played.changes <= 4;
         }
      }
   }
   Check("frame generation's own work: the budget is left, or it's the minimum", leaves);
   Check("with few pixels lost to it", fills);
   Check("and the scale is found", still);

   played = Play(FRAMES, [](int) { return Moment{.load = {.fixed_ms = 3.7f, .scene_ms = 3.f, .rest_ms = 3.f, .cpu_ms = 14.f}, .limits = {.target_ms = 10.f, .generates = true}}; });
   const auto tried = std::ranges::count_if(played.ratios, [](float ratio) { return ratio < 1.f; });
   std::printf("     %td of %d frames at a lower scale\n", tried, FRAMES);
   report("a slow CPU with frame generation: a lower scale is only tried now and then", played.ratios.back() == 1.f && tried <= FRAMES / 10, played);

   // The player lowers the frame rate limit, and then the target too: 116 fps on screen are 58 rendered ones. The waiting isn't the GPU's work.
   bool rises = true;
   for (const int unaware_frames : {0, 1, 8, 60, 1000}) // With the old target
   {
      for (const float scene_ms : {3.f, 3.9f, 5.f})
      {
         played = Play(FRAMES, [&](int frame) {
            const bool limited = frame >= 2000, aware = frame >= 2000 + unaware_frames;
            return Moment{.load = {.fixed_ms = 3.7f, .scene_ms = scene_ms, .rest_ms = 4.4f, .limit_ms = limited ? 1000.f / 58.f : 0.f}, .limits = {.target_ms = 1000.f / (aware ? 58.f : 112.f), .generates = true}};
         });
         if (played.ratios.back() != 1.f)
            std::printf("     %.1f ms of scene, %d frames with the old target: at %.3f\n", scene_ms, unaware_frames, played.ratios.back());
         rises &= played.ratios.back() == 1.f;
      }
   }
   Check("a lower limit and target: back to 100%, which now fits", rises);

   // The sliders of both pass through other values on the way
   int stuck = 0;
   for (uint32_t seed = 1; seed <= 300; seed++)
   {
      uint32_t random = seed * 2654435761u;
      const auto pick = [&random](float low, float high) {
         random = random * 1664525u + 1013904223u;
         return low + (high - low) * float(random >> 16) / 65536.f;
      };
      std::array<Moment, 12> moments;
      for (Moment& moment : moments)
      {
         const float limit_fps = pick(40.f, 130.f);
         moment = {.load = {.fixed_ms = 3.7f, .scene_ms = 3.9f, .rest_ms = 4.4f, .limit_ms = 1000.f / limit_fps}, .limits = {.target_ms = 1000.f / std::min(pick(40.f, 130.f), limit_fps * pick(0.9f, 1.3f)), .generates = true}};
      }
      moments.back() = {.load = {.fixed_ms = 3.7f, .scene_ms = 3.9f, .rest_ms = 4.4f, .limit_ms = 1000.f / 58.f}, .limits = {.target_ms = 1000.f / 58.f, .generates = true}};
      played = Play(FRAMES, [&](int frame) { return moments[std::min<size_t>(size_t(frame) / 250, moments.size() - 1)]; });
      if (played.ratios.back() < 0.97f && stuck++ < 5)
         std::printf("     seed %u: at %.3f\n", seed, played.ratios.back());
   }
   std::printf("     %d of 300 stuck\n", stuck);
   Check("after any other targets and limits too", stuck == 0);

   // A loading between two scenes
   played = Play(2000, [](int frame) { return Moment{.load = {.scene_ms = frame < 1000 ? 7.f : 24.f, .cpu_ms = frame >= 1000 && frame < 1005 ? 900.f : 0.f}}; });
   report("a loading, then a heavy scene: met within a second", played.ratios[1065] < 0.75f && played.late <= 60, played);
}

void CheckPatterns()
{
   using enum Wolfenstein2::ScalePattern;
   bool inside = true, reaches = true;
   for (int32_t pattern = 0; pattern < int32_t(Count); pattern++)
   {
      for (const float min_ratio : {0.5f, 0.71f, 1.f})
      {
         float smallest = 1.f, largest = 0.f;
         for (uint32_t frame = 0; frame < 200; frame++)
         {
            const float ratio = Wolfenstein2::GetPatternRatio(Wolfenstein2::ScalePattern(pattern), frame, min_ratio);
            smallest = std::min(smallest, ratio);
            largest = std::max(largest, ratio);
         }
         inside &= smallest >= min_ratio && largest <= 1.f;
         const bool moves = pattern >= int32_t(StepEachFrame);
         reaches &= (!moves && pattern != int32_t(Smallest)) || smallest < min_ratio + 0.026f;
         reaches &= pattern == int32_t(Smallest) || largest == 1.f;
      }
   }
   Check("the test patterns: from the minimum to 100%, and never outside", inside && reaches);
}

// ---- The engine's calls, made up ----

struct Calls
{
   int frames = 0, luma_frames = 0;
   bool can_upscale = false;
   std::optional<uint32_t> phase;
   bool upscales = false; // What Luma's callback does in the TAA
   bool scaled_source = false, scaled_target = false;
} calls;

std::array<float, 2> engine_scale = {};

void CheckCalls()
{
   std::byte frozen{0};
   Wolfenstein2::hooks = {.frame = [](void*) { calls.frames += calls.luma_frames == calls.frames + 1; },
      .scale = [] { engine_scale = {0.8f, 1.f}; },
      .taa =
         [](std::byte*, std::byte*) {
            calls.can_upscale = Wolfenstein2::post_process.can_upscale;
            calls.phase = Wolfenstein2::post_process.phase;
            Wolfenstein2::post_process.upscaled = calls.upscales;
         },
      .downsample =
         [](std::byte* arguments) {
            calls.scaled_source = arguments[Wolfenstein2::SOURCE_SCALED] != std::byte(0);
            calls.scaled_target = arguments[Wolfenstein2::TARGET_SCALED] != std::byte(0);
         },
      .current_scale = engine_scale.data(),
      .is_scale_frozen = &frozen,
      .on_frame = [] { calls.luma_frames++; }};
   Wolfenstein2::OnFrame(nullptr);
   static int start_order = 0;
   Wolfenstein2::frame_start = {.engine = [] { start_order = start_order * 10 + 1; }, .luma = [] { start_order = start_order * 10 + 2; }};
   Wolfenstein2::OnFrameStart();
   Check("the frame's start: the engine's own work, then Luma's wait", start_order == 12);
   Check("Luma's frame, then the engine's", calls.frames == 1 && calls.luma_frames == 1);

   const auto scale = [](float2 asked) {
      Wolfenstein2::luma_scale.asked = asked;
      Wolfenstein2::OnScale();
      return engine_scale;
   };
   using Scale = std::array<float, 2>;
   const auto is_drawn = [](float x, float y) { const float2 drawn = Wolfenstein2::luma_scale.drawn; return drawn.x == x && drawn.y == y; };
   Check("the engine's own scale without Luma's", scale({}) == Scale{0.8f, 1.f} && is_drawn(0.f, 0.f));
   Check("Luma's over it, at 100% too", scale({0.5f, 0.5f}) == Scale{0.5f, 0.5f} && is_drawn(0.5f, 0.5f) && scale({1.f, 1.f}) == Scale{1.f, 1.f});
   scale({0.5f, 0.5f});
   frozen = std::byte{1};
   Check("while the engine keeps the scale the drawn one stays", scale({0.75f, 0.75f}) == Scale{0.8f, 1.f} && is_drawn(0.5f, 0.5f));
   frozen = std::byte{0};

   std::array<std::byte, 0x200> frame_data = {};
   std::array<std::byte, 0x700> view = {};
   std::array<std::byte, 0x100> modes = {};
   const std::byte *view_pointer = view.data(), *modes_pointer = modes.data();
   std::memcpy(frame_data.data() + 0x28, &view_pointer, sizeof(view_pointer));
   std::memcpy(frame_data.data() + 0x20, &modes_pointer, sizeof(modes_pointer));
   view[0x672] = std::byte{29};
   const auto run = [&](bool upscales, int32_t mode, bool asynchronous) {
      constexpr float2 HALF = {0.5f, 0.5f};
      std::memcpy(frame_data.data() + 0x1A0, &HALF, sizeof(HALF));
      std::memcpy(modes.data() + 0xBC, &mode, sizeof(mode));
      frame_data[0xC] = std::byte{asynchronous};
      calls.upscales = upscales;
      Wolfenstein2::OnTaa(frame_data.data(), modes.data());
      float2 fraction;
      std::memcpy(&fraction, frame_data.data() + 0x1A0, sizeof(fraction));
      return fraction.x == 1.f && fraction.y == 1.f;
   };
   const auto downsample = [] {
      std::array<std::byte, 0x28> arguments;
      arguments.fill(std::byte{1});
      Wolfenstein2::OnDownsample(arguments.data());
      return calls.scaled_source && calls.scaled_target;
   };
   Check("the game's TAA: its fraction and downsamples stay scaled", !run(false, 6, false) && downsample() && calls.can_upscale && !Wolfenstein2::post_process.can_upscale);
   Check("the engine's phase, in the modes with jitter", calls.phase == 29u && (run(false, 5, false), !calls.phase) && (run(false, 9, false), calls.phase == 29u) && (run(false, 10, false), !calls.phase));
   Check("an upscaled one: what follows is the output's size", run(true, 6, false) && (downsample(), !calls.scaled_source && !calls.scaled_target));
   Wolfenstein2::post_process.upscaled = false; // The tonemap's callback
   Check("a downsample after the tonemap: the engine's", downsample());
   run(true, 6, false);
   Check("the next frame's TAA starts over", !run(false, 6, false) && downsample());
   run(false, 6, true);
   Check("no upscaling in an asynchronous post process", !calls.can_upscale);
}

void CheckShadingRate()
{
   using enum Wolfenstein2::CVar;
   static int32_t own = 1, number = -1, seen = -1; // `seen` by the engine's frame
   static Wolfenstein2::WantedCVars wanted;
   Wolfenstein2::shading_rate = {};
   Wolfenstein2::hooks = {};
   Wolfenstein2::hooks.frame = [](void*) { seen = number; };
   Wolfenstein2::hooks.on_frame = [] { Wolfenstein2::TakeShadingRate(&wanted); };
   const auto run = [](bool is_off) {
      wanted = {};
      wanted[size_t(AsyncPostProcess)] = 0.f;
      if (is_off)
         wanted[size_t(ShadingRate)] = 0.f;
      Wolfenstein2::OnFrame(nullptr);
      return seen;
   };
   run(true);
   Check("the shading rate without Luma's number: the variable stays among ScaleControl's", wanted[size_t(ShadingRate)] == 0.f && number == -1);
   Wolfenstein2::shading_rate = {.own = &own, .number = &number};
   const bool same = run(false) == 1;
   const bool off = run(true) == 0 && own == 1 && !wanted[size_t(ShadingRate)] && wanted[size_t(AsyncPostProcess)] == 0.f;
   Check("with it: the player's, or off with the variable untouched and out of ScaleControl's", same && off);
   own = 2; // The game's menu
   const bool stays = run(true) == 0 && own == 2;
   Check("what the menu writes meanwhile comes back in the first frame after it", stays && run(false) == 2);
   Wolfenstein2::shading_rate = {};
}

// The engine's resize, made up: it makes the water's images again if it finds another width of the output than the window's
struct
{
   std::array<uint32_t, 3> output = {0, 3840, 2160}; // The width is the second
   uint2 window = {3840, 2160};
   int32_t half_width = 1;
   uint32_t water = 1920;
   int resizes = 0;
} made_up;

void CheckDetail()
{
   static std::byte* output = reinterpret_cast<std::byte*>(made_up.output.data());
   static float model_half = 0.f;
   auto& detail = Wolfenstein2::detail;
   detail.resize = [] {
      if (made_up.window.x == 0 || made_up.output[1] == made_up.window.x)
         return;
      made_up.resizes++;
      made_up.output[1] = made_up.window.x;
      made_up.water = made_up.half_width != 0 ? made_up.window.x / 2 : made_up.window.x;
   };
   detail.output = &output;
   detail.window = &made_up.window;
   const auto run = [&detail](bool is_full) {
      detail.has_full_water = is_full;
      for (int i = 0; i < 3; i++)
         Wolfenstein2::OnResize();
      return made_up.water;
   };
   Check("the water before the variables are found: the engine's", run(true) == 1920 && made_up.resizes == 0);
   detail.water_half_width = &made_up.half_width;
   Check("all of its width in a scaled scene, made once", run(true) == 3840 && made_up.resizes == 1 && made_up.half_width == 0);
   made_up.window = {2560, 1440};
   Check("in another resolution too", run(true) == 2560 && made_up.resizes == 2);
   made_up.window = {};
   Check("nothing while minimized", run(false) == 2560 && made_up.resizes == 2 && made_up.half_width == 0 && made_up.output[1] == 2560);
   made_up.window = {2560, 1440};
   Check("the engine's again after it", run(false) == 1280 && made_up.resizes == 3 && made_up.half_width == 1);
   made_up.half_width = 0;
   made_up.water = 2560;
   Check("a player's full water: nothing to make", run(true) == 2560 && run(false) == 2560 && made_up.half_width == 0 && made_up.resizes == 3);

   detail.model_half = &model_half;
   std::byte frozen{0};
   std::array<float, 2> scale = {};
   Wolfenstein2::hooks = {.scale = [] {}, .current_scale = scale.data(), .is_scale_frozen = &frozen};
   const auto get_half = [](float fraction) {
      Wolfenstein2::luma_scale.asked = float2{fraction, fraction};
      Wolfenstein2::OnScale();
      return model_half;
   };
   Check("models: half the output's width, and the engine's own without Luma's scale", get_half(0.5f) == 1.f && get_half(0.8f) * 0.8f == 0.5f && get_half(1.f) == 0.5f && get_half(0.f) == 0.5f);
   detail.model_half = nullptr;
}

void CheckProjection()
{
   const float4 w = {0.1f, 0.2f, 0.9f, 3.f}, x = {1.2f, 0.1f, -0.3f, 2.f}, y = {-0.2f, 1.9f, 0.4f, -1.f};
   const auto get_uv = [&w](const float4& row_x, const float4& row_y) {
      const auto project = [](const float4& row) { return row.x * 5.f + row.y * -2.f + row.z * 12.f + row.w; };
      return float2{project(row_x) / project(w) * 0.5f + 0.5f, -project(row_y) / project(w) * 0.5f + 0.5f};
   };
   float4 scaled_x = x, scaled_y = y;
   Wolfenstein2::ScaleProjection(&scaled_x, &scaled_y, w, {0.5f, 0.75f});
   const float2 uv = get_uv(x, y), scaled = get_uv(scaled_x, scaled_y);
   Check("the water's rows: the same point of the scene in its corner of the image", std::abs(scaled.x - uv.x * 0.5f) < 1e-6f && std::abs(scaled.y - uv.y * 0.75f) < 1e-6f && uv.x != uv.y);
}

void CheckVariables()
{
   constexpr std::array<const char*, 15> NAMES = {"r_asyncPostProcess", "other", "vt_feedbackLodBias", "r_antialiasing", "vt_lodBias", "r_shadingRate", "r_clusteredDeferredRendering", "r_TAASafeMode", "rs_enable", "rs_forceFractionX", "r_lightScatteringQualityResClamp", "r_waterHalfRes", "r_decalPixelThresholdFadeEnd", "r_decalPixelThresholdFadeStart", "r_queryThreshold"};
   constexpr size_t ANTI_ALIASING = 3, DEFERRED = 6, SAFE_MODE = 7, SCALING = 8, FRACTION = 9, WATER = 11;
   static std::array<std::array<std::byte, 0xA0>, NAMES.size()> objects = {};
   for (size_t i = 0; i < NAMES.size(); i++)
   {
      std::byte* next = i + 1 < NAMES.size() ? objects[i + 1].data() : nullptr;
      std::memcpy(objects[i].data() + 0x48, &NAMES[i], sizeof(char*));
      std::memcpy(objects[i].data() + 0x88, &next, sizeof(next));
   }
   static int set_calls = 0;
   const std::byte* list = objects[0].data();
   const Wolfenstein2::Engine engine = {.cvars = &list, .set_cvar = [](void* cvar, const char* value, bool force) {
                                           const float number = force ? std::strtof(value, nullptr) : -9.f;
                                           const auto integer = int32_t(number);
                                           std::memcpy(static_cast<std::byte*>(cvar) + 0x30, &integer, sizeof(integer));
                                           std::memcpy(static_cast<std::byte*>(cvar) + 0x34, &number, sizeof(number));
                                           return ++set_calls > 0;
                                        }};
   Wolfenstein2::CVars cvars;
   bool passed = cvars.Find(engine);
   for (size_t i = 0; passed && i < Wolfenstein2::CVAR_COUNT; i++)
   {
      const auto cvar = Wolfenstein2::CVar(i);
      const bool is_bias = cvar == Wolfenstein2::CVar::VtBias || cvar == Wolfenstein2::CVar::VtFeedbackBias;
      const float value = is_bias ? -std::nextafter(2.f / 3.f, 1.f) - float(i) : float(i + 2) + (cvar >= Wolfenstein2::CVar::DecalFadeStart ? 0.5f : 0.f);
      cvars.Set(cvar, value);
      passed &= cvars.Get(cvar) == value;
   }
   Check("the variables by their names, exact through the engine's text, but for those whose text stays the player's", passed && set_calls == 2 && reinterpret_cast<std::byte*>(cvars.GetWaterHalfWidth()) == objects[WATER].data() + 0x30);
   const auto set_integer = [](size_t object, int32_t value) { std::memcpy(objects[object].data() + 0x30, &value, sizeof(value)); };
   const bool before = cvars.CanUpscale();
   set_integer(ANTI_ALIASING, 6);
   const bool with_taa = cvars.CanUpscale();
   set_integer(DEFERRED, 1);
   Check("upscaling only with TSSAA and without Deferred Rendering", !before && with_taa && !cvars.CanUpscale());
   const auto is_adaptive = [&](int32_t enabled, float fraction) {
      set_integer(SCALING, enabled);
      std::memcpy(objects[FRACTION].data() + 0x34, &fraction, sizeof(fraction));
      return cvars.IsAdaptive();
   };
   Check("adaptive only with the menu's Adaptive: on, without a fraction", is_adaptive(1, 0.f) && !is_adaptive(0, 0.f) && !is_adaptive(1, 0.5f) && !is_adaptive(1, 1.f));
   objects[SAFE_MODE] = {};
   Check("not found with one missing", !Wolfenstein2::CVars().Find(engine));
}

// ---- Core's pattern scan, against the plain one ----

using Luma::System::Memory::BytePattern;

std::vector<const std::byte*> ScanPlainly(std::span<const std::byte> memory, std::span<const BytePattern> pattern, bool first_only, size_t step)
{
   std::vector<const std::byte*> matches;
   for (size_t i = 0; i + pattern.size() <= memory.size() && !(first_only && !matches.empty()); i += step)
   {
      if (std::ranges::equal(pattern, memory.subspan(i, pattern.size()), [](const BytePattern& wanted, std::byte value) { return wanted.wildcard || wanted.value == value; }))
         matches.push_back(memory.data() + i);
   }
   return matches;
}

void CheckScan()
{
   using Luma::System::Memory::ANY;
   using Luma::System::Memory::ScanForPattern;
   std::mt19937 random(1);
   const auto pick = [&random](uint32_t count) { return uint32_t(random() % count); };
   bool same = true;
   size_t found = 0, at_end = 0, only_wildcards = 0;
   for (int i = 0; i < 200000; i++)
   {
      std::vector<std::byte> memory(1 + pick(40));
      for (std::byte& value : memory)
         value = std::byte(pick(3)); // Few values, for matches that overlap
      std::vector<BytePattern> pattern;
      for (size_t size = 1 + pick(6); pattern.size() < size;)
         pattern.push_back(pick(3) == 0 ? ANY : BytePattern(pick(3)));
      const bool first_only = pick(4) == 0;
      const size_t step = 1 + (pick(4) == 0 ? pick(3) : 0);
      const auto expected = ScanPlainly(memory, pattern, first_only, step);
      same &= ScanForPattern(memory, pattern, first_only, step) == expected;
      found += expected.size();
      at_end += !expected.empty() && expected.back() + pattern.size() == memory.data() + memory.size();
      only_wildcards += std::ranges::all_of(pattern, &BytePattern::wildcard);
   }
   Check("the pattern scan finds what the plain one does, in its order", same && found > 0 && at_end > 0 && only_wildcards > 0);
}

// Only mapped: none of its code runs
void CheckExecutable(const wchar_t* path)
{
   using Luma::System::Memory::PatchMemory;
   using Wolfenstein2::FollowOffset;
   const HMODULE module = LoadLibraryExW(path, nullptr, DONT_RESOLVE_DLL_REFERENCES);
   auto* base = reinterpret_cast<std::byte*>(module);
   Check("the executable is mapped", module != nullptr);
   if (!module)
      return;
   const std::span<const std::byte> code(base + 0x1000, 0x800000);
   using Luma::System::Memory::ANY;
   const std::array<std::vector<BytePattern>, 3> patterns = {{{0x48, 0x8B, ANY, 0x48}, {ANY, ANY, 0xE8, ANY, ANY, 0x00, 0x00}, {0xFF, 0x15, ANY, ANY, ANY, ANY}}};
   Check("the pattern scan as the plain one in it", std::ranges::all_of(patterns, [&](const auto& pattern) {
      const auto expected = ScanPlainly(code, pattern, false, 1);
      return !expected.empty() && Luma::System::Memory::ScanForPattern(code, pattern) == expected;
   }));
   const auto engine = Wolfenstein2::FindEngine(module);
   Check("the engine's code in the game's executable", engine.has_value());
   if (!engine)
   {
      std::printf("     not found: %s\n", std::string(engine.error()).c_str());
      return;
   }
   constexpr std::array<uint32_t, 6> CALLS = {0x7DE0ED, 0x7FD44B, 0x1121F93, 0x1122078, 0x111C505, 0x111C712}, TARGETS = {0x8495D0, 0x81F730, 0x111EA20, 0x111B780, 0x111B780, 0x111B780};
   const std::array<std::byte*, 6> sites = {engine->frame_call, engine->scale_call, engine->taa_call, engine->downsample_calls[0], engine->downsample_calls[1], engine->downsample_calls[2]};
   bool in_place = engine->phase_mask == base + 0x7DE113 && *engine->phase_mask == Wolfenstein2::VANILLA_PHASE_MASK;
   for (size_t i = 0; i < sites.size(); i++)
      in_place &= sites[i] == base + CALLS[i] && FollowOffset(sites[i] + 1) == base + TARGETS[i];
   Check("where it is, with the vanilla mask", in_place);
   Check("its scale, its GPU time and its variables", reinterpret_cast<const std::byte*>(engine->gpu_time) == base + 0x3C12F10 && reinterpret_cast<std::byte*>(engine->scale) == base + 0x3C14C60 && reinterpret_cast<std::byte*>(engine->set_cvar) == base + 0x1239140);
   std::printf("     frozen 0x%llX, variables 0x%llX\n", static_cast<unsigned long long>(engine->is_scale_frozen - base), static_cast<unsigned long long>(reinterpret_cast<const std::byte*>(engine->cvars) - base));

   // One byte in each part that Luma relies on
   constexpr uint32_t RELIED_ON[] = {0x7DE0EE, 0x8495D0, 0x7DE112, 0x7FD44C, 0x81F730, 0x1121F94, 0x111EA20, 0x1121F93 - 0x21A, 0x111EA20 + 0x79, 0x111EA20 + 0x98, 0x1122079, 0x111C506, 0x111C713, 0x111B780, 0x111B780 + 0x14, 0x111B780 + 0xBF, 0x1239140, 0x7FCD2A};
   bool refused = true;
   for (const uint32_t rva : RELIED_ON)
   {
      const std::byte vanilla = base[rva], changed = vanilla ^ std::byte{1};
      PatchMemory(base + rva, &changed, 1);
      const bool found = Wolfenstein2::FindEngine(module).has_value();
      if (found)
         std::printf("     found with 0x%X changed\n", rva);
      refused &= !found;
      PatchMemory(base + rva, &vanilla, 1);
   }
   Check("refused with any of 18 bytes changed", refused && Wolfenstein2::FindEngine(module));

   std::byte* const frame_start = Wolfenstein2::FindFrameStart(module);
   Check("the frame's start, before the input", frame_start == base + 0xA7499B && FollowOffset(frame_start + 1) == base + 0x526250);
   bool start_refused = true;
   for (const uint32_t rva : {0xA7499B, 0xA7499C, 0xA749A0, 0x526250, 0x526268})
   {
      const std::byte vanilla = base[rva], changed = vanilla ^ std::byte{1};
      PatchMemory(base + rva, &changed, 1);
      start_refused &= !Wolfenstein2::FindFrameStart(module);
      PatchMemory(base + rva, &vanilla, 1);
   }
   Check("refused with any of its 5 bytes changed, the rest isn't", start_refused && Wolfenstein2::FindEngine(module));
   if (frame_start && Wolfenstein2::InstallFrameStart(frame_start, [] {}))
   {
      const void* destination; // After the stub's jmp [rip]
      std::memcpy(&destination, FollowOffset(frame_start + 1) + 6, sizeof(destination));
      Check("its call goes to Luma's, and Luma's to the engine's", destination == reinterpret_cast<const void*>(&Wolfenstein2::OnFrameStart) && reinterpret_cast<std::byte*>(Wolfenstein2::frame_start.engine) == base + 0x526250);
   }
   else
      Check("its call is replaced", false);

   const auto shading_rate = Wolfenstein2::FindShadingRate(module);
   constexpr std::array<uint32_t, 3> SHADING_RATE = {0x111859C, 0x1121AAC, 0x1121BC1};
   const auto reads_shading_rate = [&](const void* number) { return std::ranges::all_of(SHADING_RATE, [&](uint32_t rva) { return FollowOffset(base + rva) == number; }); };
   Check("what reads the shading rate", shading_rate && std::ranges::equal(shading_rate->offsets, SHADING_RATE, {}, [base](std::byte* offset) { return uint32_t(offset - base); }) && reads_shading_rate(base + 0x2FD3370) && reinterpret_cast<const std::byte*>(shading_rate->own) == base + 0x2FD3370);
   bool rate_refused = true;
   for (const uint32_t rva : {0x1118593, 0x111859C, 0x11219D0, 0x1121AA9, 0x1121AAC, 0x1121BC0, 0x1121BC2})
   {
      const std::byte vanilla = base[rva], changed = vanilla ^ std::byte{1};
      PatchMemory(base + rva, &changed, 1);
      rate_refused &= !Wolfenstein2::FindShadingRate(module);
      PatchMemory(base + rva, &vanilla, 1);
   }
   Check("refused with any of its 7 bytes changed, the scale isn't", rate_refused && Wolfenstein2::FindEngine(module));
   if (shading_rate)
   {
      constexpr int32_t PLAYERS = 1;
      std::memcpy(base + 0x2FD3370, &PLAYERS, sizeof(PLAYERS)); // The engine's constructor would have
      Wolfenstein2::ShadingRate broken = *shading_rate;
      broken.offsets[2] = nullptr;
      Check("a read that can't be redirected: none is", !Wolfenstein2::InstallShadingRate(broken) && reads_shading_rate(base + 0x2FD3370) && !Wolfenstein2::shading_rate.number);
      Check("all of them read Luma's number, with the player's in it", Wolfenstein2::InstallShadingRate(*shading_rate) && reads_shading_rate(Wolfenstein2::shading_rate.number) && *Wolfenstein2::shading_rate.number == PLAYERS && Wolfenstein2::shading_rate.own == shading_rate->own);
      Wolfenstein2::shading_rate = {};
   }

   const auto detail = Wolfenstein2::FindDetail(module);
   Check("the resize and the models' detail", detail && detail->resize_call == base + 0x7FCB85 && FollowOffset(detail->resize_call + 1) == base + 0x7F8E80 && reinterpret_cast<const std::byte*>(detail->output) == base + 0x30A32C0 && reinterpret_cast<const std::byte*>(detail->window) == base + 0x3CBA5A0 && detail->model_offset == base + 0x111062D);
   bool detail_refused = true;
   for (const uint32_t rva : {0x7FCB85, 0x7FCB86, 0x7F8E80, 0x7F8EC3, 0x7F8EE6, 0x7F8EF5, 0x111062C, 0x111062D})
   {
      const std::byte vanilla = base[rva], changed = vanilla ^ std::byte{1};
      PatchMemory(base + rva, &changed, 1);
      detail_refused &= !Wolfenstein2::FindDetail(module);
      PatchMemory(base + rva, &vanilla, 1);
   }
   Check("refused with any of its 8 bytes changed", detail_refused);
   if (detail)
   {
      Wolfenstein2::Detail no_call = *detail;
      no_call.resize_call++;
      Check("a call that can't be replaced: the models' 0.5 stays the engine's", !Wolfenstein2::InstallDetail(no_call) && Wolfenstein2::FindDetail(module));
      const bool installed = Wolfenstein2::InstallDetail(*detail);
      Check("the models read Luma's number, and the call goes to Luma's", installed && FollowOffset(detail->model_offset) == reinterpret_cast<std::byte*>(Wolfenstein2::detail.model_half) && *Wolfenstein2::detail.model_half == 0.5f && reinterpret_cast<std::byte*>(Wolfenstein2::detail.resize) == base + 0x7F8E80 && FollowOffset(detail->resize_call + 1) != base + 0x7F8E80);
   }

   const auto is_vanilla = [&] {
      bool vanilla = true;
      for (size_t i = 0; i < sites.size(); i++)
         vanilla &= FollowOffset(sites[i] + 1) == base + TARGETS[i];
      return vanilla;
   };
   Wolfenstein2::Engine broken = *engine;
   broken.frame_call++; // Not a call, and the last one to be replaced
   Check("a call that can't be replaced: none is", !Wolfenstein2::Install(broken, nullptr) && is_vanilla());
   bool replaced = Wolfenstein2::Install(*engine, [] {});
   const std::array<const void*, 6> expected = {reinterpret_cast<const void*>(&Wolfenstein2::OnFrame), reinterpret_cast<const void*>(&Wolfenstein2::OnScale), reinterpret_cast<const void*>(&Wolfenstein2::OnTaa), reinterpret_cast<const void*>(&Wolfenstein2::OnDownsample), reinterpret_cast<const void*>(&Wolfenstein2::OnDownsample), reinterpret_cast<const void*>(&Wolfenstein2::OnDownsample)};
   for (size_t i = 0; replaced && i < sites.size(); i++)
   {
      const void* destination; // After the stub's jmp [rip]
      std::memcpy(&destination, FollowOffset(sites[i] + 1) + 6, sizeof(destination));
      replaced &= destination == expected[i];
   }
   const auto& hooks = Wolfenstein2::hooks;
   Check("the 6 calls go to Luma's, and Luma's to the engine's", replaced && reinterpret_cast<std::byte*>(hooks.frame) == base + TARGETS[0] && reinterpret_cast<std::byte*>(hooks.scale) == base + TARGETS[1] && reinterpret_cast<std::byte*>(hooks.taa) == base + TARGETS[2] && reinterpret_cast<std::byte*>(hooks.downsample) == base + TARGETS[3]);
   const bool changed = Wolfenstein2::SetJitterPhases(*engine, 32) && *engine->phase_mask == std::byte{31};
   Check("the phase count, and the vanilla one again", changed && Wolfenstein2::SetJitterPhases(*engine, 8) && *engine->phase_mask == Wolfenstein2::VANILLA_PHASE_MASK);
}
} // namespace

int wmain(int count, wchar_t** arguments)
{
   CheckSizes();
   CheckPhases();
   CheckControl();
   CheckAdaptive();
   CheckScenarios();
   CheckPatterns();
   CheckCalls();
   CheckShadingRate();
   CheckDetail();
   CheckProjection();
   CheckVariables();
   CheckScan();
   Check("no engine in another executable", !Wolfenstein2::FindEngine() && !Wolfenstein2::FindFrameStart() && !Wolfenstein2::FindDetail() && !Wolfenstein2::FindShadingRate());
   if (count > 1)
      CheckExecutable(arguments[1]);
   return failures;
}
