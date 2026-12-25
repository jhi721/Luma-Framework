#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>

#include <Windows.h>

// What FrameGenerationTest.cpp draws and its module (Main.cpp) tags: an object that moves over a still background, behind a UI that's still too,
// with a part it shows through
namespace Scene {
// One after another in the app's buffer, 32 bits a texel, without gaps
enum class Input : uint32_t
{
   Color, // With the UI
   Hudless,
   Ui,
   Depth, // R32_SFLOAT, in the render resolution like the next
   MotionVectors, // R16G16_SFLOAT, in UV, to where the pixel was
   Count
};

// The output's size by the render resolution's. The runs in HDR10 have half of it, so what is in pixels of the wrong one shows.
inline uint32_t GetRenderDivisor()
{
   static const uint32_t divisor = GetEnvironmentVariableA("LUMA_TEST_HDR", nullptr, 0) != 0 ? 2 : 1;
   return divisor;
}

constexpr uint32_t STEP = 16; // Pixels per frame, to the right
constexpr uint32_t FIRST_X = 40; // The object's left edge before it moves

struct Rect
{
   uint32_t left, top, right, bottom;

   bool Has(uint32_t x, uint32_t y) const { return x >= left && x < right && y >= top && y < bottom; }
};

constexpr uint32_t OBJECT_SIZE = 96;
constexpr uint32_t OBJECT_TOP = 140;
constexpr Rect UI = {300, 172, 380, 204}, TRANSLUCENT_UI = {200, 172, 264, 204}; // In the same rows
// Below it the object has stripes, which a step to the left and one to the right change alike: only the motion vectors tell where they are halfway.
// The rest an SDK also finds by itself, whatever they tell.
constexpr uint32_t STRIPES_TOP = UI.bottom;
constexpr Rect WHITE = {80, 40, 120, 80}, BLACK = {120, 40, 160, 80};

// Colors, as 0xAARRGGBB. Only the object is red.
constexpr std::array<uint32_t, 9> PALETTE = {0xFF5A6E82, 0xFF788CA0, 0xFF46645A, 0xFFFFFFFF, 0xFF000000, 0xFFDC7828, 0xFF963214, 0xFFFFFFFF, 0xFF000000};
constexpr uint32_t WHITE_INDEX = 3, BLACK_INDEX = 4, OBJECT_INDEX = 5, UI_INDEX = 7;
constexpr std::array<uint32_t, 2> TRANSLUCENT = {0x80606060, 0x80101010}; // Its stripes', times their alpha
constexpr uint32_t COLORS = uint32_t(PALETTE.size() * (1 + TRANSLUCENT.size())); // PALETTE, then what it is behind each of those

struct Jitter
{
   float x = 0.f, y = 0.f; // Pixels, to the right and down

   bool operator==(const Jitter&) const = default;
};

struct Frame
{
   uint32_t object_x = 0;
   bool moves = false; // The object was STEP to the left a frame ago
   Jitter jitter; // Of the camera. None of the inputs has it: less than half a pixel moves no edge of the depth's.
};

constexpr Rect GetObject(uint32_t object_x)
{
   return {object_x, OBJECT_TOP, object_x + OBJECT_SIZE, OBJECT_TOP + OBJECT_SIZE};
}

// Of a cell, without a pattern that repeats: motion could be mistaken for another
constexpr uint32_t Scramble(uint32_t x, uint32_t y)
{
   uint32_t value = x * 0x9E3779B1u ^ y * 0x85EBCA77u;
   value = (value ^ value >> 15) * 0x2C1B3C6Du;
   return value ^ value >> 12;
}

// The texel's color, under COLORS
constexpr uint32_t GetColor(uint32_t x, uint32_t y, uint32_t object_x, bool with_ui)
{
   if (with_ui && UI.Has(x, y))
      return UI_INDEX + x / 2 % 2;
   if (with_ui && TRANSLUCENT_UI.Has(x, y))
      return GetColor(x, y, object_x, false) + uint32_t(PALETTE.size()) * (1 + x / 2 % 2);
   if (const Rect object = GetObject(object_x); object.Has(x, y))
      return OBJECT_INDEX + (y >= STRIPES_TOP ? (x - object.left) / STEP : Scramble((x - object.left) / 12, (y - object.top) / 12)) % 2;
   return WHITE.Has(x, y) ? WHITE_INDEX : BLACK.Has(x, y) ? BLACK_INDEX
                                                          : Scramble(x / 40, y / 40) % 3;
}

// `ui` over a texel, as the app draws it: premultiplied
constexpr uint32_t Blend(uint32_t ui, uint32_t texel)
{
   uint32_t result = 0xFF000000;
   for (uint32_t shift = 0; shift < 24; shift += 8)
      result |= ((ui >> shift & 0xFF) + ((texel >> shift & 0xFF) * (255 - (ui >> 24)) + 127) / 255) << shift;
   return result;
}

// All the inputs of a frame, in `texels`: only written, reads of the GPU's memory take most of the test's time
inline void Fill(std::span<uint32_t> texels, uint32_t width, uint32_t height, const Frame& frame)
{
   const auto get_half = [](float value) {
      if (value == 0.f)
         return 0u;
      int exponent = 0;
      const float mantissa = std::frexp(std::abs(value), &exponent); // In [0.5, 1)
      return (value < 0.f ? 0x8000u : 0u) + (uint32_t(exponent + 13) << 10) + uint32_t(std::lround(mantissa * 2048.f)); // The mantissa's first bit is one of the exponent's
   };
   constexpr float NEAR_PLANE = 0.1f, FAR_PLANE = 1000.f;
   const auto get_depth = [](float distance) { return std::bit_cast<uint32_t>(FAR_PLANE / (FAR_PLANE - NEAR_PLANE) * (1.f - NEAR_PLANE / distance)); };
   const uint32_t object_depth = get_depth(2.f), background_depth = get_depth(100.f);
   const uint32_t motion = frame.moves ? get_half(-float(STEP) / float(width)) : 0;
   const size_t size = size_t(width) * height;
   const auto get = [&](Input input) { return texels.subspan(size_t(input) * size, size); };
   const auto color = get(Input::Color), hudless = get(Input::Hudless), ui = get(Input::Ui), depth = get(Input::Depth), motion_vectors = get(Input::MotionVectors);
   const Rect object = GetObject(frame.object_x);
   const uint32_t divisor = GetRenderDivisor();
   for (uint32_t y = 0; y < height; y++)
   {
      for (uint32_t x = 0; x < width; x++)
      {
         const size_t i = size_t(y) * width + x;
         const bool is_object = object.Has(x, y);
         const uint32_t behind = PALETTE[GetColor(x, y, frame.object_x, false)];
         const uint32_t over = UI.Has(x, y) ? PALETTE[GetColor(x, y, frame.object_x, true)] : TRANSLUCENT_UI.Has(x, y) ? TRANSLUCENT[x / 2 % 2]
                                                                                                                       : 0;
         hudless[i] = behind;
         ui[i] = over;
         color[i] = Blend(over, behind);
         if (x % divisor != 0 || y % divisor != 0)
            continue;
         const size_t rendered = size_t(y / divisor) * (width / divisor) + x / divisor;
         depth[rendered] = is_object ? object_depth : background_depth;
         motion_vectors[rendered] = is_object ? motion : 0;
      }
   }
}
} // namespace Scene
