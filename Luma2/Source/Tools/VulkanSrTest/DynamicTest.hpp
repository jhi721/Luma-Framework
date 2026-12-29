#pragma once

// A render resolution that changes from frame to frame, for each upscaler: one feature for all sizes from half of the output to all of it, and no frame that
// is worse than those at a constant half (LUMA_TEST_DYNAMIC)

#include <algorithm>
#include <array>
#include <cstdio>
#include <format>
#include <span>
#include <string>
#include <string_view>

#include "Frames.hpp"

// In steps of 2.5% of the output, as Wolfenstein II's
inline constexpr int MIN_STEP = 20, MAX_STEP = 40;

// What the app and its module do for it
struct DynamicTestApp
{
   void (*choose)(const char* provider, int model);
   void (*set_step)(int step, int part);
   void (*set_dynamic)(uint32_t max_width, uint32_t max_height, int preset);
   const char* (*get_provider)();
   const char* (*get_errors)(const char* provider);
   const Buffer& image;
   const Buffer& reference;
   int& frame_index;
};

// `draw_frame(size, presents, reads, resets)`
template <typename DrawFrame>
void TestDynamicResolution(const DynamicTestApp& app, Size output, bool is_nvidia, DrawFrame&& draw_frame)
{
   struct Upscaler
   {
      const char* provider;
      const char* name;
      int preset = 0; // DLSS's setting
   };

   // DLSS's K is made for the smallest size, L and M for the largest one
   static constexpr std::array NVIDIA = {Upscaler{"DLSS", "DLSS K", 4}, Upscaler{"DLSS", "DLSS L", 5}, Upscaler{"DLSS", "DLSS M", 6}, Upscaler{"FSR 3", "FSR 3"}, Upscaler{"FSR 4", "FSR 4"}, Upscaler{"XeSS", "XeSS"}, Upscaler{"Luma TAA", "Luma TAA"}};
   static constexpr std::array AMD = {Upscaler{"FSR 3", "FSR 3"}, Upscaler{"XeSS", "XeSS"}, Upscaler{"Luma TAA", "Luma TAA"}};

   constexpr int WARM = 16, FRAMES = 44; // The history is there after the first ones, at the sequence's first size

   struct Sequence
   {
      const char* name;
      int (*get_step)(int frame); // From the last warm one, which is 0
      bool resets = false;
   };

   constexpr std::array SEQUENCES = {
      Sequence{"a constant 50%", [](int) { return MIN_STEP; }},
      Sequence{"a restart at 50%", [](int) { return MIN_STEP; }, true},
      Sequence{"a step up each frame", [](int frame) { return std::min(MIN_STEP + frame, MAX_STEP); }},
      Sequence{"a step down each frame", [](int frame) { return std::max(MAX_STEP - frame, MIN_STEP); }},
      Sequence{"a step every 13 frames", [](int frame) { return MIN_STEP + 8 - (frame + 12) / 13; }},
      Sequence{"from 50 to 100% and back every 8 frames", [](int frame) { return (frame + 7) / 8 % 2 == 0 ? MIN_STEP : MAX_STEP; }},
      Sequence{"50 and 100% in turns", [](int frame) { return frame % 2 == 0 ? MIN_STEP : MAX_STEP; }},
      Sequence{"another size each frame", [](int frame) { return MIN_STEP + frame * 13 % (MAX_STEP - MIN_STEP + 1); }},
   };
   constexpr size_t CONSTANT = 0, RESTART = 1;
   constexpr std::array FROM_ALL = {3, 5}; // Of those, the ones that are also done with a provider whose first frame has the output's size

   const auto get_size = [&](int step) { return Size{output.width * uint32_t(step) / MAX_STEP, output.height * uint32_t(step) / MAX_STEP}; };
   const std::span<const Upscaler> upscalers = is_nvidia ? std::span<const Upscaler>(NVIDIA) : std::span<const Upscaler>(AMD);
   for (const Upscaler& upscaler : upscalers)
   {
      app.choose(upscaler.provider, 0);
      double constant_error = 0., limit = 0.;
      const auto play = [&](const Sequence& sequence, const std::string& name) {
         double worst = 0.;
         int worst_frame = 0;
         size_t invalid = 0;
         std::string first_invalid;
         app.frame_index = 0;
         app.set_step(int(Step::Dynamic), 0);
         for (int i = 0; i < FRAMES; i++)
         {
            const bool reads = i >= WARM;
            draw_frame(get_size(sequence.get_step(std::max(i - WARM + 1, 0))), i % 8 == 0, reads, sequence.resets && i == WARM);
            if (!reads)
               continue;
            const Comparison result = Compare(app.image, app.reference, output, output.width, 1.f, 0.f, false);
            if (result.error > worst)
            {
               worst = result.error;
               worst_frame = i - WARM;
            }
            if (invalid == 0)
               first_invalid = result.first_invalid;
            invalid += result.invalid;
         }
         Report(invalid == 0, name + ", every value is a color", std::to_string(invalid) + " aren't" + first_invalid);
         const std::string errors = app.get_errors(upscaler.provider);
         Report(errors.empty(), name + ", the module's checks", errors);
         return std::pair(worst, std::format("the worst frame {:.2f}%, {} after the first change, at a constant 50% {:.2f}%", worst * 100., worst_frame, constant_error * 100.));
      };
      for (const int first : {MIN_STEP, MAX_STEP})
      {
         // Without a dynamic resolution first, so that the provider is made again, with that size in its first frame
         const Size size = get_size(first);
         app.set_step(int(Step::Upscale), 0);
         for (int i = 0; i < 4; i++)
            draw_frame(get_size(MIN_STEP), true, false, false);
         app.set_dynamic(output.width, output.height, upscaler.preset);
         app.set_step(int(Step::Dynamic), 0);
         for (int i = 0; i < 4; i++)
            draw_frame(size, true, false, false);
         Report(std::string_view(app.get_provider()) == upscaler.provider, std::format("{} runs, started at {}%", upscaler.name, first * 100 / MAX_STEP), app.get_provider());
         for (size_t i = 0; i < SEQUENCES.size(); i++)
         {
            if (first == MAX_STEP && !std::ranges::contains(FROM_ALL, int(i)))
               continue;
            const std::string name = std::format("{}, {}{}", upscaler.name, SEQUENCES[i].name, first == MAX_STEP ? ", started at 100%" : "");
            const auto [worst, text] = play(SEQUENCES[i], name);
            if (i == CONSTANT)
            {
               constexpr double WORSE = 1.15; // The frames of a constant size differ by less
               constant_error = worst;
               limit = worst * WORSE;
               printf("       %s: %.2f%%\n", name.c_str(), worst * 100.);
            }
            else if (i == RESTART)
               Report(worst > limit, name + " would be seen", text); // Or the limit says nothing
            else
               Report(worst < limit, name + ", no frame is worse", text);
         }
      }
   }
}
