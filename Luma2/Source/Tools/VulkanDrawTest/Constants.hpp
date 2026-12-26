#pragma once

#include <array>
#include <cstdint>

// What Dxvk9Test.cpp sets and the module (Readback.cpp) must read of it, for each draw by its number. The module has the number from the frame and the triangle
// that is drawn, not from a constant, which could be another draw's.
namespace DrawConstants {
constexpr uint32_t DRAWS = 240; // Per frame

// The shader of every third draw indexes its constants, so DXVK uploads them all
constexpr bool IsSkinned(uint32_t draw) { return draw % 3 == 2; }

constexpr std::array<uint32_t, 10> PLAIN = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
constexpr std::array<uint32_t, 10> SKINNED = {0, 1, 2, 3, 6, 7, 230, 231, 233, 234};

constexpr uint32_t PIXEL = 256; // Added to a pixel shader's registers, for values of their own

// The draw that set a register last: only every eighth sets c4 and c5, and one in 16 sets nothing
constexpr uint32_t GetSetter(uint32_t draw, uint32_t reg)
{
   if (reg == 4 || reg == 5) // The pixel shader's c5 too
      return draw - draw % 8;
   return draw % 16 == 15 ? draw - 1 : draw;
}

// Whole numbers, so that every one is exact
constexpr std::array<float, 4> GetValue(uint32_t setter, uint32_t reg)
{
   const uint32_t mixed = (setter * 2654435761u) ^ (reg * 40503u);
   return {float(setter & 0xFFFFFF), float(reg), float(mixed & 0xFFFFFF), float(mixed >> 8)};
}

struct Result
{
   uint64_t draws = 0;
   uint64_t failed = 0; // Not read
   char error[256] = {}; // The last reason why a shader's constants weren't found
   uint64_t wrong = 0; // Registers
   uint32_t first_wrong = 0; // Its draw, with what was read and what was set
   std::array<float, 4> read = {}, set = {};
   uint64_t from_copies = 0, from_mapped = 0;
};
} // namespace DrawConstants
