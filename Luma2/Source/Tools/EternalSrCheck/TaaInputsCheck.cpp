// The part of DOOM Eternal's super resolution that reads the TAA's constants (TaaInputs.hpp), on 36 frames in a row captured in the game: the file
// that is its first argument, a phase's 9 weights per line. Then what decides who draws a frame, and the engine's functions behind it (Engine.hpp) in the
// game's executables, whose paths are the other arguments. Built and run by Check.py. Exit code: the failures.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <numbers>
#include <optional>
#include <string>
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

   constexpr float ANY_SCALE = std::numeric_limits<float>::max();
   using DoomEternal::GetMinimumScale;
   Check("the engine is held only with an upscaler", GetMinimumScale(0.f, ANY_SCALE, true) == 1.f && GetMinimumScale(0.f, ANY_SCALE, false) == 0.f);
   Check("NVIDIA DLSS's own limits stay", GetMinimumScale(0.5f, 0.5f, true) == 0.5f && GetMinimumScale(0.f, 0.7f, true) == 0.f && GetMinimumScale(0.6f, ANY_SCALE, true) == 0.6f);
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
   Check("nothing is found in another executable", !DoomEternal::FindFunction<DoomEternal::SetScaleLimits>(DoomEternal::Patterns::SET_SCALE_LIMITS) && !DoomEternal::FindFunction<DoomEternal::StartNgx>(DoomEternal::Patterns::START_NGX));
   for (int i = 2; i < count; i++)
      CheckExecutable(arguments[i]);
   return failures;
}
