// The part of DOOM Eternal's super resolution that reads the TAA's constants (TaaInputs.hpp), on 36 frames in a row captured in the game: the file
// that is its first argument, a phase's 9 weights per line. Then what decides who draws a frame, and the engine's functions behind it (Engine.hpp) in the
// game's executables, whose paths are the other arguments. Built and run by Check.py. Exit code: the failures.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <numbers>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Engine.hpp"
#include "TaaInputs.hpp"

namespace {
using DoomEternal::Kernel;

int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

DoomEternal::TaaView GetView(const Kernel& k)
{
   // Captured with the vertical field of view of 77.5 degrees
   DoomEternal::TaaView view = {};
   view.projection_matrix_z = {0.f, 0.f, -1.00001f, -0.0600004f};
   view.projection_matrix_y = {0.f, 1.24481f, 0.f, 0.f};
   view.filter_weights_0_1 = {{{k[0], k[1], k[2], k[3]}, {k[4], k[5], k[6], k[7]}}};
   view.filter_weights_2.x = k[8];
   return view;
}

double Halton(int index, int base)
{
   double result = 0.0, fraction = 1.0;
   for (; index > 0; index /= base)
   {
      fraction /= base;
      result += (index % base) * fraction;
   }
   return result;
}

// What the engine does to a vertex, step by step: "GetSubPixelOffset" for the phase, the vertex shaders' "xy += offset * w" and "y = -y", and a viewport of
// positive height
std::array<double, 2> MoveVertex(int phase, double width, double height)
{
   const std::array offset = {(2.0 * Halton(phase + 1, 3) - 1.0) / width, (2.0 * Halton(phase + 1, 2) - 1.0) / height};
   constexpr double W = 7.0;
   const auto get_pixel = [&](bool moves) {
      const double x = 0.3 * W + (moves ? offset[0] * W : 0.0);
      double y = -0.2 * W + (moves ? offset[1] * W : 0.0);
      y = -y;
      return std::array{(x / W + 1.0) / 2.0 * width, (y / W + 1.0) / 2.0 * height};
   };
   const auto moved = get_pixel(true), still = get_pixel(false);
   return {moved[0] - still[0], moved[1] - still[1]};
}

void CheckJitter(const std::vector<Kernel>& frames)
{
   bool found = frames.size() == 36, ordered = true;
   std::optional<uint32_t> last;
   for (const Kernel& frame : frames)
   {
      const std::optional<uint32_t> phase = DoomEternal::FindJitterPhase(GetView(frame));
      found &= phase.has_value();
      ordered &= !last || (phase && *phase == (*last + 1) % DoomEternal::JITTER_PHASES);
      last = phase;
   }
   Check("the phase of all 36 captured frames is found", found);
   Check("they follow each other", ordered);
   double error = 0.0;
   for (int phase = 0; phase < 32; phase++)
   {
      const DoomEternal::float2 jitter = DoomEternal::GetJitter(phase);
      const std::array<double, 2> moved = MoveVertex(phase, 3840.0, 2160.0);
      error = std::max({error, std::abs(jitter.x - moved[0]), std::abs(jitter.y - moved[1])});
   }
   Check("the jitter is how far the vertex shaders move the image, in pixels, y down", error < 1e-6);

   // "r_TAAResolveFilter"'s other kernels, by the distance over the radius of 1.5, and Mitchell's with another "r_TAASharpening"
   const auto pi = std::numbers::pi;
   const auto cubic = [](double x, std::array<double, 4> inner, std::array<double, 4> outer) {
      const std::array<double, 4>& c = x < 1.0 ? inner : outer;
      return x <= 2.0 ? ((c[0] * x + c[1]) * x + c[2]) * x + c[3] : 0.0;
   };
   const std::vector<std::function<double(double)>> kernels = {
      [](double) { return 1.0; },
      [](double d) { return std::max(1.0 - d, 0.0); },
      [](double d) { return std::exp(-2.0 * d * d); },
      [&](double d) { return cubic(2.0 * d, {3, -6, 0, 4}, {-1, 6, -12, 8}); },
      [&](double d) { return cubic(2.0 * d, {9, -15, 0, 6}, {-3, 15, -24, 12}); },
      [](double d) { return d < 1.0 ? 1.0 - (3.0 - 2.0 * d) * d * d : 0.0; },
      [=](double d) { return d < 1.0 ? 0.5 + 0.5 * std::cos(pi * d) : 0.0; },
      [=](double d) { return d < 1.0 ? 0.54 + 0.46 * std::cos(pi * d) : 0.0; },
      [=](double d) { return d < 1.0 ? 0.42323 + 0.49755 * std::cos(pi * d) + 0.07922 * std::cos(2.0 * pi * d) : 0.0; },
      [=](double d) { return d < 1.0 ? 0.35875 + 0.48829 * std::cos(pi * d) + 0.14128 * std::cos(2.0 * pi * d) + 0.01168 * std::cos(3.0 * pi * d) : 0.0; },
      [=](double d) { return d < 1e-5 ? 1.0 : d < 1.0 ? std::pow(std::sin(pi * d) / (pi * d), 2.0)
                                                      : 0.0; },
      [&](double d) { return cubic(2.0 * d * 0.9, {7, -12, 0, 16.0 / 3.0}, {-7.0 / 3.0, 12, -20, 32.0 / 3.0}); },
      [&](double d) { return cubic(2.0 * d * 1.1, {7, -12, 0, 16.0 / 3.0}, {-7.0 / 3.0, 12, -20, 32.0 / 3.0}); },
   };
   bool refused = true;
   for (const auto& kernel : kernels)
   {
      for (int phase = 0; phase < 32; phase++)
      {
         std::array<double, 9> weights;
         double sum = 0.0;
         for (int i = 0; i < 9; i++)
            sum += weights[i] = kernel(std::hypot(i % 3 - 1 + Halton(phase + 1, 3) - 0.5, i / 3 - 1 + Halton(phase + 1, 2) - 0.5) / 1.5);
         Kernel normalized;
         std::ranges::transform(weights, normalized.begin(), [sum](double weight) { return float(weight / sum); });
         refused &= !DoomEternal::FindJitterPhase(GetView(normalized));
      }
   }
   Check("no phase from the engine's other kernels and sharpenings", refused);
   Kernel broken = frames.empty() ? Kernel() : frames[0];
   broken[4] = std::numeric_limits<float>::quiet_NaN();
   Check("no phase without jitter, without weights and from NaN", !DoomEternal::FindJitterPhase(GetView({0, 0, 0, 0, 1, 0, 0, 0, 0})) && !DoomEternal::FindJitterPhase(GetView({})) && !DoomEternal::FindJitterPhase(GetView(broken)));
}

void CheckProjection()
{
   DoomEternal::TaaView view = GetView({});
   const auto captured = DoomEternal::FindProjection(view);
   Check("the captured projection: 77.5 degrees, 0.06 to some 6000", captured && std::abs(captured->vertical_fov * 57.29578f - 77.55f) < 0.1f && std::abs(captured->near_plane - 0.06f) < 1e-4f && captured->far_plane > 3000.f && captured->far_plane < 12000.f);
   // Of a near and a far plane, as the shader takes the view depth back: near at a depth of 0, far at 1
   constexpr float NEAR_PLANE = 0.06f, FAR_PLANE = 160.f;
   view.projection_matrix_z = {0.f, 0.f, -FAR_PLANE / (FAR_PLANE - NEAR_PLANE), -FAR_PLANE * NEAR_PLANE / (FAR_PLANE - NEAR_PLANE)};
   const auto other = DoomEternal::FindProjection(view);
   Check("another one's near and far planes", other && std::abs(other->near_plane - NEAR_PLANE) < 1e-5f && std::abs(other->far_plane - FAR_PLANE) < 0.5f);
   view.projection_matrix_z.z = -1.f;
   const auto endless = DoomEternal::FindProjection(view);
   Check("an endless one is finite", endless && std::isfinite(endless->far_plane) && endless->far_plane > 1000.f);
   bool refused = true;
   for (const auto& [z, w, y] : {std::array{0.f, 0.f, 1.2f}, {-1.00001f, -0.06f, 0.f}, {-1.00001f, 0.06f, 1.2f}, {-1.00001f, -0.06f, std::numeric_limits<float>::quiet_NaN()}, {std::numeric_limits<float>::quiet_NaN(), -0.06f, 1.2f}})
   {
      view.projection_matrix_z = {0.f, 0.f, z, w};
      view.projection_matrix_y.y = y;
      refused &= !DoomEternal::FindProjection(view);
   }
   Check("no projection from broken constants", refused);
}

void CheckHistories()
{
   using DoomEternal::IsHistoryLost;
   Check("a history is lost without a frame and after a pause, not by jobs that are a frame ahead or behind", IsHistoryLost(0, 1) && !IsHistoryLost(9, 10) && !IsHistoryLost(9, 11) && IsHistoryLost(9, 12) && !IsHistoryLost(10, 9) && !IsHistoryLost(10, 10));
   DoomEternal::ExposureHistory<int> history;
   Check("no exposure before the first one", !history.Find(5));
   history.Add(5, 50);
   Check("the only one, also of the same frame", history.Find(5) == 50 && history.Find(6) == 50);
   history.Add(6, 60);
   Check("the last frame's, not the frame's own, whose image isn't written yet", history.Find(6) == 50 && history.Find(7) == 60);
   history.Add(6, 61); // A second post process
   Check("two in a frame count as one", history.Find(6) == 50 && history.Find(7) == 61);
   Check("none after a pause", !history.Find(9));
   history.Add(100, 1000);
   Check("after a pause not the one from before it", history.Find(100) == 1000);
   history.Add(101, 1010);
   history.Remove([](int value) { return value == 1010; });
   Check("not one whose image is gone", history.Find(101) == 1000);
   history.Remove([](int value) { return value == 1000; });
   Check("none when all are gone", !history.Find(101));
   history.Add(102, 1020);
   Check("and again after that", history.Find(103) == 1020);
}

void CheckFlow()
{
   using DoomEternal::FindFallback;
   using DoomEternal::FrameState;
   using DoomEternal::FullSizeGate;
   using DoomEternal::SrFallback;
   Check("the upscaler draws with everything there", FindFallback({true, true, true, true}) == SrFallback::None);
   Check("the reason is the first thing that is missing", FindFallback({false, false, false, false}) == SrFallback::Inputs && FindFallback({true, false, false, false}) == SrFallback::Scaled && FindFallback({true, true, false, false}) == SrFallback::NoJitter && FindFallback({true, true, true, false}) == SrFallback::Inputs);

   DoomEternal::UpscalerHistory history;
   const bool starts_lost = history.IsLost(10);
   history.End(SrFallback::None, 10);
   const bool goes_on = !history.IsLost(11);
   history.End(SrFallback::Exposure, 11);
   const bool lost_after_fallback = history.IsLost(12);
   history.End(SrFallback::None, 12);
   const bool goes_on_again = !history.IsLost(13);
   history.Drop();
   Check("the upscaler starts over at first, after a single frame of the game's TAA and with another size, only then", starts_lost && goes_on && lost_after_fallback && goes_on_again && history.IsLost(13));

   constexpr DoomEternal::uint2 OUTPUT = {3840, 2160}, SCALED = {3802, 2139};
   // The number of the first frame of the output's size that passes, 0 if none of 2000 does
   const auto count_wait = [&](FullSizeGate& gate, bool is_held) {
      for (int frame = 1; frame <= 2000; frame++)
      {
         if (gate.Pass(OUTPUT, OUTPUT, is_held))
            return frame;
      }
      return 0;
   };
   FullSizeGate held, free;
   Check("a full size scene passes at once", held.Pass(OUTPUT, OUTPUT, true) && free.Pass(OUTPUT, OUTPUT, false));
   Check("a scaled one doesn't, in either direction", !held.Pass(SCALED, OUTPUT, true) && !free.Pass(SCALED, OUTPUT, false) && !FullSizeGate().Pass({3840, 2139}, OUTPUT, true) && !FullSizeGate().Pass({3802, 2160}, OUTPUT, true) && !FullSizeGate().Pass({3878, 2182}, OUTPUT, true));
   Check("held at 100% the upscaler is back in a few frames, else after a long while", count_wait(held, true) == int(FullSizeGate::HELD_FRAMES) && count_wait(free, false) == int(FullSizeGate::FREE_FRAMES));
   for (const bool is_held : {true, false})
   {
      FullSizeGate gate;
      int changes = 0;
      bool last = true;
      for (int frame = 0; frame < 6000; frame++) // A scale that moves every 20 frames
      {
         const bool passes = gate.Pass(frame / 20 % 2 ? SCALED : OUTPUT, OUTPUT, is_held);
         changes += passes != last;
         last = passes;
      }
      Check(is_held ? "no flipping, also if the hold does nothing" : "no flipping without the hold", changes <= (is_held ? 5 : 1));
   }
   FullSizeGate again;
   again.Pass(SCALED, OUTPUT, true);
   for (int frame = 0; frame < 5000; frame++)
      again.Pass(OUTPUT, OUTPUT, true);
   again.Pass(SCALED, OUTPUT, true);
   Check("a long time at 100% makes the wait short again", count_wait(again, true) == int(FullSizeGate::HELD_FRAMES));

   // Luma's render scale: another size that both know of, and that the engine has a few frames later
   constexpr DoomEternal::uint2 HALF = {1920, 1080};
   bool follows = true;
   for (const bool is_held : {true, false})
   {
      FullSizeGate scaled;
      for (int frame = 0; frame < 5; frame++)
         scaled.Pass(OUTPUT, OUTPUT, is_held);
      for (int change = 0; change < 6; change++) // One right after the other
      {
         const DoomEternal::uint2 old_size = change % 2 ? HALF : OUTPUT, new_size = change % 2 ? OUTPUT : HALF;
         scaled.Expect();
         for (int frame = 0; frame < 3; frame++)
            follows &= !scaled.Pass(old_size, new_size, is_held);
         for (int frame = 0; frame < 20; frame++)
            follows &= scaled.Pass(new_size, new_size, is_held);
      }
   }
   Check("after a change of the render scale the upscaler is back with the first frame of the new size", follows);
   FullSizeGate waiting;
   waiting.Pass(SCALED, OUTPUT, false);
   waiting.Expect();
   Check("also when it had to wait before", !waiting.Pass(OUTPUT, HALF, false) && waiting.Pass(HALF, HALF, false));
   FullSizeGate moving;
   moving.Expect();
   for (int frame = 0; frame < 200; frame++)
      moving.Pass(HALF, HALF, true);
   moving.Pass(SCALED, HALF, true);
   Check("a render scale that changes by itself later keeps the upscaler away", !moving.Pass(OUTPUT, HALF, true) && count_wait(moving, true) == int(FullSizeGate::HELD_FRAMES));
   FullSizeGate deaf;
   deaf.Expect();
   for (uint32_t frame = 0; frame < FullSizeGate::SETTLING_FRAMES + 1; frame++)
      deaf.Pass(SCALED, HALF, false);
   FullSizeGate following;
   const bool starts_still = !following.IsFollowing();
   following.Expect();
   bool is_told = true;
   for (uint32_t frame = 0; frame < FullSizeGate::SETTLING_FRAMES; frame++)
   {
      following.Pass(OUTPUT, HALF, true);
      is_told &= following.IsFollowing();
   }
   following.Pass(OUTPUT, HALF, true);
   is_told &= !following.IsFollowing();
   following.Expect();
   following.Pass(OUTPUT, HALF, true);
   following.Pass(HALF, HALF, true);
   Check("the engine is following from the change to the first frame of the new size, for a while at most", starts_still && is_told && !following.IsFollowing());
   Check("an engine that didn't follow in time is one that changes by itself", !deaf.Pass(HALF, HALF, false));

   using DoomEternal::IsSmallScene;
   Check("a scene is small if either side is", IsSmallScene(HALF, OUTPUT) && IsSmallScene({3840, 2139}, OUTPUT) && IsSmallScene({3802, 2160}, OUTPUT) && !IsSmallScene(OUTPUT, OUTPUT));
   const DoomEternal::TaaView view = DoomEternal::GetTaaView({.projection_matrix_z = {1, 2, 3, 4}, .projection_matrix_y = {5, 6, 7, 8}, .render_view_size = {9, 10, 11, 12}, .motion_blur_parms = {13, 14, 15, 16}, .depth_range_bias = {17, 18, 19, 20}});
   Check("the constants of the pass without a TAA are where the TAA's are", view.projection_matrix_z.w == 4 && view.projection_matrix_y.y == 6 && view.render_view_size.x == 9 && view.motion_blur_parms.w == 16 && view.weapon_depth_end == 17 && view.weapon_depth_bias == 18);
   Check("the scene's size is where the shader has it", offsetof(DoomEternal::TaaInputs, render_size) == 19 * 16 + 8 && offsetof(DoomEternal::TaaInputs, has_blur_layers) == 19 * 16);
   Check("the size of the targets as the TAA has it", DoomEternal::GetTexSize({1920, 1080}) == DoomEternal::float4{1920.f, 1080.f, 1.f / 1920.f, 1.f / 1080.f});

   using DoomEternal::GetBaseSize;
   using DoomEternal::GetWantedScale;
   bool rounds = true;
   for (const DoomEternal::uint2 size : {OUTPUT, DoomEternal::uint2{2560, 1440}, {1920, 1080}, {3440, 1440}, {5120, 2160}, {1366, 768}, {1280, 720}})
   {
      for (const uint32_t percent : {100u, 77u, 67u, 59u, 50u})
         rounds &= GetBaseSize(size, float(percent) / 100.f) == DoomEternal::uint2{(size.x * percent + 50) / 100, (size.y * percent + 50) / 100};
   }
   using DoomEternal::MIN_RENDER_SCALE;
   Check("the size at 100, 77, 67, 59 and 50% is rounded on each side", rounds && GetBaseSize({2560, 1440}, 0.59f) == DoomEternal::uint2{1510, 850} && GetBaseSize({1, 1}, MIN_RENDER_SCALE) == DoomEternal::uint2{1, 1});
   bool is_half = GetBaseSize(OUTPUT, MIN_RENDER_SCALE) == HALF;
   for (uint32_t side = 1; side <= 8192; side++)
      is_half &= GetBaseSize({side, 8193 - side}, MIN_RENDER_SCALE) == DoomEternal::uint2{(side + 1) / 2, (8194 - side) / 2};
   Check("the least scale is 50%, never more than a 2x upscale, also of odd sizes", is_half);
   bool refuses = GetWantedScale(0.5f, {true, true, true, true, false}) == 0.5f;
   for (int missing = 0; missing < 5; missing++)
      refuses &= GetWantedScale(0.5f, {missing != 0, missing != 1, missing != 2, missing != 3, missing == 4}) == 1.f;
   Check("only with the hooks, Luma, an upscaler and the TAA, and unless it's held at 100%", refuses);
   DoomEternal::RenderScale unknown;
   Check("the engine is told of a change once", unknown.Ask(0.5f) && !unknown.Ask(0.5f) && unknown.Ask(1.f) && !unknown.Ask(1.f));
   Check("without the engine's code nothing is Luma's", !unknown.IsLumas() && !unknown.GetRatio());

   using DoomEternal::GetLodBiasOffset;
   bool is_wanted = GetLodBiasOffset(std::nullopt) == 0.f && GetLodBiasOffset(2.f) == 0.f;
   for (const float percent : {0.77f, 0.67f, 0.59f, 0.5f})
      is_wanted &= std::abs(2.f * std::log2(percent) + GetLodBiasOffset(1.f / percent) - (std::log2(percent) - 1.f)) < 1e-5f;
   Check("mip bias: with the engine's it's log2(scale) - 1, and nothing is added at 100%", is_wanted && std::abs(GetLodBiasOffset(1.f / 0.77f) + 0.623f) < 1e-3f);
   bool adds = true, is_back = true;
   for (const float players : {0.f, -0.5f, 0.3f})
   {
      float value = players;
      for (int frame = 0; frame < 1000; frame++)
      {
         DoomEternal::RunWithOffset(&value, -0.623f, [&] { adds &= value == players + -0.623f; });
         is_back &= value == players;
      }
   }
   Check("mip bias: Luma's part is on top of the player's value", adds);
   Check("mip bias: which is back after each frame, to the bit", is_back);
   float written = 0.f;
   DoomEternal::RunWithOffset(&written, -0.623f, [&] { written = 0.25f; });
   Check("mip bias: a value from the console in between stays", written == 0.25f);
   alignas(8) std::array<float, 5> object = {0.f, 0.f, 0.f, 0.5f, 0.f};
   auto* pointer = reinterpret_cast<std::byte*>(object.data());
   const bool is_found = DoomEternal::GetLodBias(&pointer) == &object[3];
   pointer++;
   bool is_refused = !DoomEternal::GetLodBias(&pointer);
   for (std::byte* const other : {static_cast<std::byte*>(nullptr), reinterpret_cast<std::byte*>(0x10000000000000), reinterpret_cast<std::byte*>(GetModuleHandleW(nullptr))})
   {
      pointer = other;
      is_refused &= !DoomEternal::GetLodBias(&pointer);
   }
   pointer = reinterpret_cast<std::byte*>(object.data());
   object[3] = std::numeric_limits<float>::quiet_NaN();
   Check("mip bias: only a registered variable with a number is written", is_found && is_refused && !DoomEternal::GetLodBias(&pointer));

   constexpr float ANY_SCALE = std::numeric_limits<float>::max();
   using DoomEternal::GetMinimumScale;
   Check("the engine is held only with an upscaler", GetMinimumScale(0.f, ANY_SCALE, true) == 1.f && GetMinimumScale(0.f, ANY_SCALE, false) == 0.f);
   Check("NVIDIA DLSS's own limits stay", GetMinimumScale(0.5f, 0.5f, true) == 0.5f && GetMinimumScale(0.f, 0.7f, true) == 0.f && GetMinimumScale(0.6f, ANY_SCALE, true) == 0.6f);
}

// The render scale of an upscaler that fails
void CheckScaleHold()
{
   using DoomEternal::RenderScaleHold;
   using DoomEternal::SrFallback;
   constexpr RenderScaleHold::Choice HALF = {.scale = 0.5f, .upscaler = 0, .output = {3840, 2160}};
   // The frames until it changes its mind, 0 if it never does
   const auto count = [&](RenderScaleHold& hold, SrFallback fallback) {
      const bool was_held = hold.IsHeld();
      for (uint32_t frame = 1; frame <= 100000; frame++)
      {
         hold.End(fallback, false, was_held ? 1.f : HALF.scale);
         hold.Update(HALF);
         if (hold.IsHeld() != was_held)
            return frame;
      }
      return 0u;
   };
   const auto run = [&](RenderScaleHold& hold, uint32_t frames, SrFallback fallback, bool is_following = false, float asked = 0.5f) {
      for (uint32_t frame = 0; frame < frames; frame++)
         hold.End(fallback, is_following, asked);
      return hold.IsHeld();
   };
   const auto start = [&] {
      RenderScaleHold hold;
      hold.Update(HALF);
      return hold;
   };

   RenderScaleHold hold = start();
   Check("hold: not without a failure", !hold.IsHeld() && count(hold, SrFallback::None) == 0);
   const uint32_t failed = count(hold, SrFallback::NoJitter);
   Check("hold: 100% after 120 failed frames, with the reason", failed == 120 && hold.GetReason() == SrFallback::NoJitter);
   Check("hold: it stays while the upscaler fails there too", count(hold, SrFallback::Exposure) == 0 && hold.GetReason() == SrFallback::NoJitter);
   Check("hold: the user's scale again after 60 drawn frames", count(hold, SrFallback::None) == 60 && hold.GetReason() == SrFallback::None);

   hold = start();
   bool doubles = true;
   for (uint32_t round = 0; round < 12; round++)
      doubles &= count(hold, SrFallback::Failed) == 120 && count(hold, SrFallback::None) == (60u << std::min(round, 8u));
   Check("hold: twice as long each time that it fails again, up to 15360 frames", doubles);
   run(hold, RenderScaleHold::STABLE_FRAMES - 1, SrFallback::None);
   count(hold, SrFallback::Failed);
   const bool stays_long = count(hold, SrFallback::None) == RenderScaleHold::MAX_DRAWN_FRAMES;
   run(hold, RenderScaleHold::STABLE_FRAMES, SrFallback::None);
   count(hold, SrFallback::Failed);
   Check("hold: a short one again only after a long good run below 100%", stays_long && count(hold, SrFallback::None) == 60);

   hold = start();
   run(hold, 119, SrFallback::Failed);
   run(hold, 1, SrFallback::None);
   const bool in_a_row = !run(hold, 119, SrFallback::Failed) && run(hold, 1, SrFallback::Failed);
   run(hold, 59, SrFallback::None, false, 1.f);
   run(hold, 1, SrFallback::Failed, false, 1.f);
   Check("hold: only frames in a row count, at both sizes", in_a_row && count(hold, SrFallback::None) == 60);

   hold = start();
   run(hold, 60, SrFallback::Failed);
   const bool ignores = !run(hold, 1000, SrFallback::Scaled, true) && !run(hold, 59, SrFallback::Failed) && run(hold, 1, SrFallback::Failed);
   hold = start();
   Check("hold: frames in which the engine follows don't count, other failures do", ignores && run(hold, 120, SrFallback::Inputs, true));
   hold = start();
   DoomEternal::FullSizeGate gate;
   gate.Expect();
   uint32_t frames = 0;
   for (; frames < 1000 && !hold.IsHeld(); frames++)
   {
      const bool passes = gate.Pass(HALF.output, {1920, 1080}, true);
      hold.End(passes ? SrFallback::None : SrFallback::Scaled, gate.IsFollowing(), HALF.scale);
   }
   Check("hold: an engine that never follows gets 60 frames more", frames == 180);

   hold = start();
   const bool is_free = !run(hold, 1000, SrFallback::Failed, false, 1.f);
   run(hold, 120, SrFallback::Failed);
   Check("hold: nothing counts while the engine is asked for the other size", is_free && run(hold, 1000, SrFallback::None) && count(hold, SrFallback::None) == 60);

   bool starts_over = true;
   for (const RenderScaleHold::Choice& other : {RenderScaleHold::Choice{.scale = 0.67f, .upscaler = 0, .output = {3840, 2160}}, {.scale = 0.5f, .upscaler = 1, .output = {3840, 2160}}, {.scale = 0.5f, .upscaler = 0, .output = {2560, 1440}}})
   {
      hold = start();
      count(hold, SrFallback::Failed);
      count(hold, SrFallback::None);
      count(hold, SrFallback::Failed);
      hold.Update(other);
      starts_over &= !hold.IsHeld() && !run(hold, 119, SrFallback::Failed) && run(hold, 1, SrFallback::Failed) && run(hold, 59, SrFallback::None, false, 1.f) && !run(hold, 1, SrFallback::None, false, 1.f);
   }
   Check("hold: another scale, upscaler or output size starts over at once", starts_over);
}

// The bloom's targets, by the engine's own frame on made up ones: 0x1CD9D20 compares all sizes, 0x1CDD6D0 makes them right
void CheckBloom(HMODULE module, const DoomEternal::RenderScaleCode& engine, DoomEternal::RenderScale& scale)
{
   using DoomEternal::uint2;
   using Luma::System::Memory::PatchMemory;
   auto* const base = reinterpret_cast<std::byte*>(module);
   static std::optional<DoomEternal::BloomCode> code;
   code = DoomEternal::FindBloomCode(module);
   const auto is_at = [base](const auto* found, size_t address) { return reinterpret_cast<const std::byte*>(found) == base + address; };
   const bool is_found = code && is_at(code->compare_images, 0x1CD9D20) && is_at(code->compare_target, 0x1C74900) && is_at(code->resize_target, 0x1C743C0) && is_at(code->pyramid, 0x66E3210) && is_at(code->shared, 0x66E32B0) &&
      is_at(code->lens_flares, 0x66E3378) && is_at(code->refraction, 0x66E3B88);
   Check("bloom: the engine's functions and its targets are found", is_found);
   if (!is_found)
      return;
   std::byte* const compare_images = base + 0x1CD9D20;
   std::byte* const resize_images = base + 0x1CDD6D0;
   int accepted = 0;
   for (std::byte* const at : {compare_images, resize_images, base + 0x1C74900, base + 0x1C743C0, compare_images + 0x321, compare_images + 0x32C, compare_images + 0x371, compare_images + 0x404, compare_images + 0x447, compare_images + 0xAC6, compare_images + 0xAEF,
           resize_images + 0x2CD, resize_images + 0x2D8, resize_images + 0x30D, resize_images + 0x334, resize_images + 0x33A, resize_images + 0x388, resize_images + 0x53A, resize_images + 0x579, resize_images + 0x596, resize_images + 0xDD2, resize_images + 0xE0C})
   {
      const std::byte vanilla = *at, changed = vanilla ^ std::byte{1};
      PatchMemory(at, &changed, 1);
      accepted += DoomEternal::FindBloomCode(module).has_value();
      PatchMemory(at, &vanilla, 1);
   }
   Check("bloom: refused with other code or other operands", accepted == 0);

   // An image that only notes its size, and a target of one image
   struct Engine
   {
      alignas(16) std::array<std::array<std::byte, 0x130>, 64> images = {};
      alignas(16) std::array<std::array<std::byte, 0x230>, 64> targets = {};
      alignas(16) std::array<std::byte, 0x700> accumulations = {};
      size_t image_count = 0, target_count = 0;

      std::byte* AddImage()
      {
         std::byte* const image = images[image_count++].data();
         *reinterpret_cast<int32_t*>(image + 0x6C) = 1;
         image[0xE0] = std::byte{1};
         return image;
      }

      std::byte* AddTarget(std::byte* image)
      {
         std::byte* const target = targets[target_count++].data();
         *reinterpret_cast<std::byte**>(target + 0x10) = image;
         return target;
      }
   };

   static Engine made;
   const auto set = [base](size_t address, void* value) { *reinterpret_cast<void**>(base + address) = value; };
   const auto get_size = [](const std::byte* image) { return uint2{*reinterpret_cast<const uint32_t*>(image + 0x64), *reinterpret_cast<const uint32_t*>(image + 0x68)}; };
   for (const size_t address : {0x66E2F78, 0x66E2F88, 0x66E2F90, 0x66E2F98, 0x66E2FA0, 0x66E2FA8, 0x66E2FC8, 0x66E3188})
      set(address, made.AddImage());
   for (const size_t address : {0x66E31F8, 0x66E3200, 0x66E32C8, 0x66E32D0, 0x66E32D8})
      set(address, made.AddTarget(made.AddImage()));
   std::byte* const other_image = made.AddImage();
   std::byte* const other = made.AddTarget(other_image);
   set(0x66E3400, other);
   *reinterpret_cast<std::byte**>(made.accumulations.data() + 0x548) = made.AddTarget(made.AddImage());
   std::vector<std::pair<const std::byte*, uint32_t>> bloom_images;
   std::vector<std::pair<const std::byte*, uint32_t>> bloom_targets;
   const auto add = [&](std::byte* image, uint32_t shift) {
      bloom_images.emplace_back(image, shift);
      bloom_targets.emplace_back(made.AddTarget(image), shift);
      return const_cast<std::byte*>(bloom_targets.back().first);
   };
   std::array<std::byte*, 18> pyramid = {}, pyramid_targets = {};
   for (uint32_t i = 0; i < 18; i++)
   {
      pyramid[i] = made.AddImage();
      pyramid_targets[i] = add(pyramid[i], 1 + i / 3);
      set(0x66E3210 + 8 * i, pyramid_targets[i]);
   }
   for (uint32_t i = 0; i < 3; i++)
      set(0x66E32B0 + 8 * i, add(pyramid[6 + 3 * i], 3 + i));
   static DoomEternal::BloomSize bloom;
   bloom.Use(*code);
   Check("bloom: without all of the engine's targets it's no error", !bloom.GetSize(nullptr) && !DoomEternal::GetBloomShift(*code, nullptr) && !DoomEternal::GetBloomShift(*code, other));
   set(0x66E3378, add(made.AddImage(), 2));
   for (size_t i = 0; i < 4; i++)
      *reinterpret_cast<std::byte**>(made.accumulations.data() + 0x5F0 + 8 * i) = add(made.AddImage(), 1);
   set(0x66E3B88, made.accumulations.data());
   bool has_shifts = !DoomEternal::GetBloomShift(*code, other);
   for (const auto& [target, shift] : bloom_targets)
      has_shifts &= DoomEternal::GetBloomShift(*code, target) == shift && !bloom.GetSize(target);
   Check("bloom: every target has its step, others none, and before the first frame no size is Luma's", has_shifts);

   // The engine's render system, whose current view is the main one, and r_augmentAuraBlurRadiusScale
   static std::array<void*, 64> functions;
   functions.fill(reinterpret_cast<void*>(+[]() -> void* { return made.accumulations.data(); }));
   set(0x66E2C30, functions.data());
   static std::array<float, 4> variable = {0.f, 0.f, 0.f, 1.f};
   set(0x66E9E90, variable.data());
   base[0x66E3840] = std::byte{1}; // With 0x66E3400, which has the base size
   // The hooks as they are in the game
   static int resizes = 0;
   const DoomEternal::CompareTarget on_compare = [](void* target, int32_t width, int32_t height, int32_t depth) {
      const uint2 size = bloom.GetSize(target).value_or(uint2{uint32_t(width), uint32_t(height)});
      return code->compare_target(target, int32_t(size.x), int32_t(size.y), depth);
   };
   const DoomEternal::ResizeTarget on_resize = [](void* target, int32_t width, int32_t height, int32_t depth) {
      const uint2 size = bloom.GetSize(target).value_or(uint2{uint32_t(width), uint32_t(height)});
      resizes += code->compare_target(target, int32_t(size.x), int32_t(size.y), depth);
      code->resize_target(target, int32_t(size.x), int32_t(size.y), depth);
   };
   const auto redirect = [](std::byte* function, size_t size, const void* from, void* to) {
      int count = 0;
      for (std::byte* at = function; at < function + size; at++)
      {
         if (*at == std::byte{0xE8} && DoomEternal::GetOperand<void>(at, 1) == from)
            count += Luma::System::Memory::RedirectCall(at, to) != nullptr;
      }
      return count;
   };
   const int compares = redirect(compare_images, 0xB31, reinterpret_cast<const void*>(code->compare_target), reinterpret_cast<void*>(on_compare));
   const int resize_calls = redirect(resize_images, 0xE2D, reinterpret_cast<const void*>(code->resize_target), reinterpret_cast<void*>(on_resize));
   Check("bloom: the engine's frame calls both functions for its targets", compares == 16 && resize_calls == 22);
   const auto apply = [&](float percent) {
      scale.Ask(percent);
      engine.update();
      scale.Apply();
   };
   // Whether the engine found an image of another size. `during`: between its two functions.
   const auto run_frame = [&](const std::function<void()>& during = {}) {
      const std::array<int32_t, 2> view = {*engine.base[0], *engine.base[1]}, output = {*engine.output[0], *engine.output[1]};
      bloom.Begin(scale, output.data());
      const bool is_other = code->compare_images(view.data(), output.data());
      if (during)
         during();
      resizes = 0;
      reinterpret_cast<void (*)(const int32_t*, const int32_t*)>(resize_images)(view.data(), output.data());
      return is_other;
   };
   const auto has_sizes = [&](uint2 size) {
      return std::ranges::all_of(bloom_images, [&](const auto& image) { return get_size(image.first) == uint2{std::max(size.x >> image.second, 1u), std::max(size.y >> image.second, 1u)}; });
   };
   const auto set_output = [&](uint2 size) { *engine.output[0] = int32_t(size.x), *engine.output[1] = int32_t(size.y); };
   const auto stays = [&] { return !run_frame() && resizes == 0 && !run_frame() && resizes == 0; };
   *engine.is_dlss_active = 0;
   bool has_outputs = true, settles = true, leaves_others = true;
   for (const uint2 output : {uint2{3840, 2160}, uint2{2560, 1440}, uint2{3440, 1440}, uint2{1280, 720}})
   {
      set_output(output);
      for (const float percent : {1.f, 0.77f, 0.5f, 0.67f, 0.59f, 1.f, 0.5f})
      {
         apply(percent);
         run_frame();
         has_outputs &= has_sizes(output);
         settles &= stays();
         leaves_others &= get_size(other_image) == DoomEternal::GetBaseSize(output, percent);
         has_outputs &= bloom.GetWidth() == (percent < 1.f ? output.x / 2 : 0);
      }
   }
   Check("bloom: at every scale and output size it has the output's", has_outputs);
   Check("bloom: after the frame of a change no image is made again, also those with two targets", settles);
   Check("bloom: the engine's other images have the base size", leaves_others);

   constexpr std::array<int32_t, 2> TINY = {40, 20};
   bloom.Begin(scale, TINY.data());
   Check("bloom: no side is less than a pixel", bloom.GetSize(pyramid_targets[17]) == uint2{1, 1} && bloom.GetSize(pyramid_targets[12]) == uint2{1, 1} && bloom.GetSize(pyramid_targets[0]) == uint2{20, 10});

   set_output({3840, 2160});
   apply(0.5f);
   run_frame();
   run_frame([&] { apply(1.f); });
   const bool is_kept = resizes == 0 && has_sizes({3840, 2160});
   run_frame([&] { apply(0.5f); });
   run_frame();
   Check("bloom: a change of the scale between the comparison and the resize waits for the next frame", is_kept && has_sizes({3840, 2160}) && stays());

   *engine.is_dlss_active = 1;
   run_frame();
   Check("bloom: with the game's own DLSS the engine's sizes stay", has_sizes({1920, 1080}) && bloom.GetWidth() == 0 && stays());
   *engine.is_dlss_active = 0;
   run_frame();
   Check("bloom: and Luma's are back after it", has_sizes({3840, 2160}) && stays());
}

// The engine's base size and Luma's, by the engine's own functions
void CheckRenderScale(HMODULE module)
{
   using Luma::System::Memory::PatchMemory;
   using Size = std::array<int32_t, 2>;
   auto* const base = reinterpret_cast<std::byte*>(module);
   static std::optional<DoomEternal::RenderScaleCode> code;
   static DoomEternal::RenderScale scale;
   code = DoomEternal::FindRenderScaleCode(module);
   const auto is_at = [base](const auto* found, size_t address) { return reinterpret_cast<const std::byte*>(found) == base + address; };
   Check("render scale: the four functions are found", code && is_at(code->update, 0x1CBFA60) && is_at(code->refresh, 0x1CBEF80) && is_at(code->change_mode, 0x1CC04D0) && is_at(code->get_ratio, 0x1CBF920));
   if (!code)
      return;
   const bool has_variables = is_at(code->base[0], 0x39AABDC) && is_at(code->base[1], 0x39AABE0) && is_at(code->output[0], 0x39AABE4) && is_at(code->output[1], 0x39AABE8) && is_at(code->is_dlss_active, 0x667EC53);
   Check("render scale: its variables, by the function's operands", has_variables);
   if (!has_variables)
      return;
   auto* const change_mode = reinterpret_cast<std::byte*>(code->change_mode);
   Check("render scale: the mode change writes the same ones", DoomEternal::GetOperand<int32_t>(change_mode, 0x455) == code->base[0] && DoomEternal::GetOperand<int32_t>(change_mode, 0x45B) == code->base[1]);
   auto* const update = reinterpret_cast<std::byte*>(code->update);
   auto* const refresh = reinterpret_cast<std::byte*>(code->refresh);
   auto* const get_ratio = reinterpret_cast<std::byte*>(code->get_ratio);
   bool refused = true;
   for (std::byte* const at : {update, refresh, change_mode, get_ratio, update + 0x26, update + 0x41, update + 0x5B, update + 0x67, get_ratio + 0x18, refresh + 0x17})
   {
      const std::byte vanilla = *at, changed = vanilla ^ std::byte{1};
      PatchMemory(at, &changed, 1);
      refused &= !DoomEternal::FindRenderScaleCode(module);
      PatchMemory(at, &vanilla, 1);
   }
   Check("render scale: refused with other code or other operands", refused);

   uint8_t& is_dlss_available = *DoomEternal::GetOperand<uint8_t>(update, 0x6, 1);
   const auto get_base = [] { return Size{*code->base[0], *code->base[1]}; };
   const auto set_output = [](Size size) { *code->output[0] = size[0], *code->output[1] = size[1]; };
   is_dlss_available = *code->is_dlss_active = 0;
   scale.Use(*code);
   bool applies = true, is_undone = true;
   for (const Size output : {Size{3840, 2160}, {2560, 1440}, {3440, 1440}})
   {
      for (const int32_t percent : {77, 67, 59, 50})
      {
         set_output(output);
         scale.Ask(float(percent) / 100.f);
         code->update();
         applies &= get_base() == output;
         scale.Apply();
         applies &= get_base() == Size{(output[0] * percent + 50) / 100, (output[1] * percent + 50) / 100} && *code->output[0] == output[0] && *code->output[1] == output[1];
         scale.Ask(1.f);
         code->update();
         scale.Apply();
         is_undone &= get_base() == output && !scale.GetRatio();
      }
   }
   Check("render scale: after the engine's function the base size is Luma's", applies);
   Check("render scale: at 100% it's the engine's again", is_undone);

   // The engine's render system has nothing but its functions here
   std::byte* functions = base + 0x2EAD3F8;
   void* const render_system = &functions;
   set_output({3840, 2160});
   scale.Ask(0.59f);
   code->update();
   scale.Apply();
   const std::optional<float> ratio = scale.GetRatio();
   const float without_dlss = code->get_ratio(render_system);
   is_dlss_available = *code->is_dlss_active = 1;
   const float engines = code->get_ratio(render_system);
   Check("render scale: the ratio is the one that the engine has with its own DLSS, without which it's 1", ratio == engines && engines > 1.69f && engines < 1.7f && without_dlss == 1.f);

   // The game's own DLSS, without NGX: it wants 1440p
   constexpr std::byte RETURN{0xC3};
   PatchMemory(DoomEternal::GetOperand<std::byte>(update, 0x4F), &RETURN, 1);
   static std::array<int32_t, 4> variable = {0, 0, 2, 0};
   *DoomEternal::GetOperand<int32_t*>(update, 0x10) = variable.data();
   *DoomEternal::GetOperand<int32_t>(update, 0x55) = 2560;
   *DoomEternal::GetOperand<int32_t>(update, 0x61) = 1440;
   *code->is_dlss_active = 0;
   code->update();
   scale.Apply();
   Check("render scale: the game's own DLSS keeps its size and ratio", *code->is_dlss_active == 1 && get_base() == Size{2560, 1440} && !scale.GetRatio() && !scale.IsLumas());
   variable[2] = 0;
   code->update();
   scale.Apply();
   Check("render scale: and Luma's is back after it", get_base() == Size{2266, 1274} && scale.IsLumas());

   // The call at the present, through the engine's lock: the executable's imports aren't resolved here
   is_dlss_available = 0;
   auto* const lock = reinterpret_cast<CRITICAL_SECTION*>(DoomEternal::GetOperand<std::byte>(refresh, 0x9));
   InitializeCriticalSection(lock);
   for (const auto& [address, function] : {std::pair<size_t, void*>{0x2A1B4F8, reinterpret_cast<void*>(&TryEnterCriticalSection)}, {0x2A1B4E8, reinterpret_cast<void*>(&EnterCriticalSection)}, {0x2A1B4F0, reinterpret_cast<void*>(&LeaveCriticalSection)}})
      PatchMemory(base + address, &function, sizeof(function));
   static CRITICAL_SECTION* held = nullptr;
   static bool was_locked = false;
   held = lock;
   DoomEternal::WriteBaseSize hooked = [] {
      was_locked = held->OwningThread == reinterpret_cast<HANDLE>(uintptr_t(GetCurrentThreadId()));
      code->update();
      scale.Apply();
   };
   Luma::System::Memory::RedirectCall(refresh + 0x16, reinterpret_cast<void*>(hooked));
   scale.Ask(0.5f);
   code->refresh();
   Check("render scale: the engine's locked call applies it, and unlocks", was_locked && get_base() == Size{1920, 1080} && !lock->OwningThread);

   // The mip bias that the engine gives its samplers, with its variables and its Vulkan samplers made up
   const std::optional<DoomEternal::LodBiasCode> lod_bias = DoomEternal::FindLodBiasCode(module);
   const bool has_lod_bias = lod_bias && is_at(lod_bias->update, 0x1D0AFA0) && is_at(lod_bias->variable, 0x6685D60);
   Check("mip bias: the engine's function and its variable are found", has_lod_bias);
   if (!has_lod_bias)
      return;
   auto* const update_samplers = reinterpret_cast<std::byte*>(lod_bias->update);
   bool is_refused = !DoomEternal::GetLodBias(lod_bias->variable);
   for (std::byte* const at : {update_samplers, update_samplers + 0x100, update_samplers + 0xF7})
   {
      const std::byte vanilla = *at, changed = vanilla ^ std::byte{1};
      PatchMemory(at, &changed, 1);
      is_refused &= !DoomEternal::FindLodBiasCode(module);
      PatchMemory(at, &vanilla, 1);
   }
   Check("mip bias: refused with other code, and before the variable is registered", is_refused);

   struct Variable
   {
      void* functions = nullptr;
      int32_t integer = 0;
      float number = 0.f;
   };

   static Variable zero, players, one = {.integer = 1};
   for (const auto& [address, value] : {std::pair<size_t, Variable*>{0x6686BC0, &zero}, {0x66F0BA0, &zero}, {0x6685D60, &players}, {0x6685DE0, &one}, {0x6685E60, &zero}, {0x66F0C20, &zero}, {0x66F0D20, &zero}})
      *reinterpret_cast<Variable**>(base + address) = value;
   static std::array<void*, 16> no_samplers;
   no_samplers.fill(reinterpret_cast<void*>(+[]() -> void* { return nullptr; }));
   static void* const manager = no_samplers.data();
   *reinterpret_cast<const void**>(base + 0x39B28A0) = &manager;
   std::array<int32_t, 64> view = {};
   view[0x98 / 4] = 1; // Anti-aliasing
   alignas(16) std::array<float, 128> samplers = {};
   const auto get_bias = [&](bool is_lumas) {
      const auto run = [&] { lod_bias->update(samplers.data(), view.data()); };
      if (is_lumas)
         DoomEternal::RunWithOffset(DoomEternal::GetLodBias(lod_bias->variable), DoomEternal::GetLodBiasOffset(scale.GetRatio()), run);
      else
         run();
      return samplers[0x2C / 4];
   };
   set_output({3840, 2160});
   bool is_engines = true, is_lumas = true, is_restored = true;
   for (const float own : {0.f, -0.25f})
   {
      players.number = own;
      for (const float percent : {1.f, 0.77f, 0.67f, 0.59f, 0.5f})
      {
         scale.Ask(percent);
         code->update();
         scale.Apply();
         const float added = percent < 1.f ? own : 0.f;
         is_engines &= std::abs(get_bias(false) - (percent < 1.f ? 2.f * std::log2(percent) + own : -1.f)) < 1e-3f;
         is_lumas &= std::abs(get_bias(true) - (std::log2(percent) - 1.f + added)) < 1e-3f;
         is_restored &= players.number == own;
      }
   }
   Check("mip bias: the engine's own is 2 * log2(scale), and -1 at 100% alone", is_engines);
   Check("mip bias: with Luma's part the engine has log2(scale) - 1 plus the player's value", is_lumas);
   Check("mip bias: the player's value stays", is_restored);
   *code->is_dlss_active = 1;
   Check("mip bias: the game's own DLSS keeps the engine's", get_bias(true) == get_bias(false));
   *code->is_dlss_active = 0;

   CheckBloom(module, *code, scale);
}

void CheckExecutable(const std::string& path)
{
   const HMODULE module = LoadLibraryExA(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
   if (!module)
      return Check("the executable is loaded", false);
   const bool is_sandbox = path.contains("SandBox");
   std::printf("     %s\n", path.c_str());
   auto* const base = reinterpret_cast<std::byte*>(module);
   std::byte* const limits_at = base + (is_sandbox ? 0x1FA22A0 : 0x1CEEC30);
   std::byte* const ngx_at = base + (is_sandbox ? 0x2AB0290 : 0x2268E40);
   const auto find_limits = [module] { return DoomEternal::FindFunction<DoomEternal::SetScaleLimits>(DoomEternal::Patterns::SET_SCALE_LIMITS, module); };
   const auto find_ngx = [module] { return DoomEternal::FindFunction<DoomEternal::StartNgx>(DoomEternal::Patterns::START_NGX, module); };
   const DoomEternal::SetScaleLimits set_limits = find_limits();
   Check("the scale's limits and NGX's start are found", reinterpret_cast<std::byte*>(set_limits) == limits_at && reinterpret_cast<std::byte*>(find_ngx()) == ngx_at);
   if (reinterpret_cast<std::byte*>(set_limits) == limits_at)
   {
      // The engine's function, run on an object of the test: the highest level at 0x10, the lowest at 0x14
      const auto get_levels = [&](float minimum, bool holds) {
         std::array<int32_t, 16> scale;
         scale.fill(-1);
         constexpr float ANY_SCALE = std::numeric_limits<float>::max();
         set_limits(scale.data(), DoomEternal::GetMinimumScale(minimum, ANY_SCALE, holds), ANY_SCALE);
         return std::array{scale[4], scale[5]};
      };
      Check("held, the engine only has its level 0", get_levels(0.f, true) == std::array{0, 0});
      Check("and all 32 again after that", get_levels(0.f, false) == std::array{31, 0});
   }
   const auto is_refused = [](std::byte* at, const auto& find) {
      const std::byte vanilla = *at, changed = vanilla ^ std::byte{1};
      Luma::System::Memory::PatchMemory(at, &changed, 1);
      const bool refused = !find();
      Luma::System::Memory::PatchMemory(at, &vanilla, 1);
      return refused;
   };
   Check("refused with other code", is_refused(limits_at, find_limits) && is_refused(limits_at + 0x50, find_limits) && is_refused(ngx_at, find_ngx) && is_refused(ngx_at + 0x57, find_ngx));
   if (!is_sandbox)
      CheckRenderScale(module);
}
} // namespace

int main(int count, char** arguments)
{
   std::vector<Kernel> frames;
   std::ifstream file(count > 1 ? arguments[1] : "");
   for (Kernel frame; file >> frame[0] >> frame[1] >> frame[2] >> frame[3] >> frame[4] >> frame[5] >> frame[6] >> frame[7] >> frame[8];)
      frames.push_back(frame);
   CheckJitter(frames);
   CheckProjection();
   CheckHistories();
   CheckFlow();
   CheckScaleHold();
   Check("nothing is found in another executable", !DoomEternal::FindFunction<DoomEternal::SetScaleLimits>(DoomEternal::Patterns::SET_SCALE_LIMITS) && !DoomEternal::FindFunction<DoomEternal::StartNgx>(DoomEternal::Patterns::START_NGX) && !DoomEternal::FindRenderScaleCode() && !DoomEternal::FindLodBiasCode() && !DoomEternal::FindBloomCode());
   for (int i = 2; i < count; i++)
      CheckExecutable(arguments[i]);
   return failures;
}
