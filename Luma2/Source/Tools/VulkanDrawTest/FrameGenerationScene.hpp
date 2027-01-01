#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>
#include <utility>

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
   UiAlpha, // R8_UNORM: 8 bits a texel. Only with Frame::layers.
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

// What of the UI the module tags
constexpr uint32_t UI_INPUT_HUDLESS = 1, UI_INPUT_COLOR = 2, UI_INPUT_ALPHA = 4, UI_INPUTS_DEFAULT = UI_INPUT_HUDLESS | UI_INPUT_COLOR;

// What DLSS-G is told of the alpha of a UI that is drawn in linear light and presented in PQ
enum class Alpha : uint8_t
{
   Own, // The one it's drawn with, and 1 of 255 where that is 0
   Presented, // How much of a small change behind it is missing from the presented values
   Brightest, // Own, or its brightest channel where that is more: what is added to the scene has no alpha
   Opaque,
};

struct Frame
{
   uint32_t object_x = 0;
   bool moves = false; // The object was STEP to the left a frame ago
   Jitter jitter; // Of the camera. None of the inputs has it: less than half a pixel moves no edge of the depth's.
   bool layers = false; // LAYERS over a background that moves too, by half as much, in place of the two UIs
   bool blends_linear = false; // Them, as a game does whose UI is in the scene before its output is encoded for HDR
   Alpha alpha = Alpha::Own;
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

// ---- Frame::layers ----

struct Layer
{
   const char* name;
   Rect rect;
   std::array<uint32_t, 2> colors; // Premultiplied, of its glyphs and between them
   bool is_gradient = false; // The first one fades out to the right, in 8 steps
};

// Outside the rows that tell where the object is (FindObject), and not red
constexpr std::array<Layer, 6> LAYERS = {{{"solid box", UI, {0xFFFFFFFF, 0xFF000000}},
   {"solid text", {60, 260, 260, 292}, {0xFFE0F0FF, 0}},
   {"half panel", TRANSLUCENT_UI, {0x80606060, 0x80101010}},
   {"dark panel", {60, 60, 260, 100}, {0xFFE0F0FF, 0x80000000}},
   {"additive text", {300, 260, 500, 292}, {0x006090A0, 0}},
   {"additive glow", {300, 60, 500, 100}, {0x006090A0, 0x006090A0}, true}}};

constexpr uint32_t GetLayerColor(const Layer& layer, uint32_t x, uint32_t y)
{
   const uint32_t color = layer.colors[Scramble(x / 3, y / 4) % 2];
   if (!layer.is_gradient)
      return color;
   const uint32_t step = 8 - (x - layer.rect.left) * 8 / (layer.rect.right - layer.rect.left);
   return ((color >> 16 & 0xFF) * step / 8) << 16 | ((color >> 8 & 0xFF) * step / 8) << 8 | (color & 0xFF) * step / 8;
}

constexpr uint32_t GetLayersBackground(uint32_t x, uint32_t y, uint32_t object_x)
{
   constexpr std::array<uint32_t, 4> CELLS = {0xFF202830, 0xFF5A6E82, 0xFFE8F0F8, 0xFF46645A};
   return CELLS[Scramble((x + 4096 - (object_x - FIRST_X) / 2) / 20, y / 20) % CELLS.size()];
}

inline float DecodeSrgb(uint32_t value)
{
   const float encoded = float(value & 0xFF) / 255.f;
   return encoded <= 0.04045f ? encoded / 12.92f : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
}

// Blend in linear light
inline uint32_t BlendLinear(uint32_t ui, uint32_t texel)
{
   uint32_t result = 0xFF000000;
   for (uint32_t shift = 0; shift < 24; shift += 8)
   {
      const float linear = std::min(DecodeSrgb(ui >> shift) + DecodeSrgb(texel >> shift) * (1.f - float(ui >> 24) / 255.f), 1.f);
      result |= uint32_t(std::lround((linear <= 0.0031308f ? linear * 12.92f : 1.055f * std::pow(linear, 1.f / 2.4f) - 0.055f) * 255.f)) << shift;
   }
   return result;
}

// Of one texel, in 255ths. `ui`: its color and alpha over `behind`.
inline uint32_t GetUiAlpha(uint32_t ui, uint32_t behind, const Frame& frame)
{
   if (ui == 0)
      return 0;
   if (frame.alpha == Alpha::Opaque)
      return 255;
   float alpha = float(ui >> 24) / 255.f;
   if (frame.alpha == Alpha::Brightest)
      alpha = std::max(alpha, float(std::max({ui >> 16 & 0xFF, ui >> 8 & 0xFF, ui & 0xFF})) / 255.f);
   if (frame.alpha == Alpha::Presented && frame.blends_linear)
   {
      // PQ's slope, of linear light whose 1 is the paper white of the runs in HDR10
      const auto get_slope = [](float linear) {
         const auto encode = [](float value) {
            const float power = std::pow(value * 203.f / 10000.f, 0.1593017578125f);
            return std::pow((0.8359375f + 18.8515625f * power) / (1.f + 18.6875f * power), 78.84375f);
         };
         linear = std::max(linear, 0.002f);
         return (encode(linear * 1.05f) - encode(linear * 0.95f)) / linear;
      };
      float through = 0.f;
      for (uint32_t shift = 0; shift < 24; shift += 8)
      {
         const float linear = DecodeSrgb(behind >> shift);
         through += (1.f - alpha) * get_slope(DecodeSrgb(ui >> shift) + linear * (1.f - alpha)) / get_slope(linear) / 3.f;
      }
      alpha = std::clamp(1.f - through, 0.f, 1.f);
   }
   return std::max(uint32_t(std::lround(alpha * 255.f)), 1u);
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
   const uint32_t background_motion = frame.moves && frame.layers ? get_half(-float(STEP) / 2.f / float(width)) : 0;
   const size_t size = size_t(width) * height;
   const auto get = [&](Input input) { return texels.subspan(size_t(input) * size, size); };
   const auto color = get(Input::Color), hudless = get(Input::Hudless), ui = get(Input::Ui), depth = get(Input::Depth), motion_vectors = get(Input::MotionVectors), ui_alpha = get(Input::UiAlpha);
   const Rect object = GetObject(frame.object_x);
   const uint32_t divisor = GetRenderDivisor();
   for (uint32_t y = 0; y < height; y++)
   {
      uint32_t alphas = 0; // Of four texels
      for (uint32_t x = 0; x < width; x++)
      {
         const size_t i = size_t(y) * width + x;
         const bool is_object = object.Has(x, y);
         const uint32_t behind = frame.layers && !is_object ? GetLayersBackground(x, y, frame.object_x) : PALETTE[GetColor(x, y, frame.object_x, false)];
         uint32_t over = UI.Has(x, y) ? PALETTE[GetColor(x, y, frame.object_x, true)] : TRANSLUCENT_UI.Has(x, y) ? TRANSLUCENT[x / 2 % 2]
                                                                                                                 : 0;
         if (frame.layers)
         {
            const auto layer = std::ranges::find_if(LAYERS, [&](const Layer& layer) { return layer.rect.Has(x, y); });
            over = (layer == LAYERS.end() ? 0 : GetLayerColor(*layer, x, y));
            alphas |= GetUiAlpha(over, behind, frame) << x % 4 * 8;
            if (x % 4 == 3)
               ui_alpha[i / 4] = std::exchange(alphas, 0);
         }
         hudless[i] = behind;
         ui[i] = over;
         color[i] = (frame.blends_linear && over != 0 ? BlendLinear(over, behind) : Blend(over, behind));
         if (x % divisor != 0 || y % divisor != 0)
            continue;
         const size_t rendered = size_t(y / divisor) * (width / divisor) + x / divisor;
         depth[rendered] = is_object ? object_depth : background_depth;
         motion_vectors[rendered] = is_object ? motion : background_motion;
      }
   }
}
} // namespace Scene
