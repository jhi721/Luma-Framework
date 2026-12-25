#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace Luma {
namespace Effects {
namespace RCAS {
// The shader's constant buffer
struct SharpenParams
{
   float width = 1.f;
   float height = 1.f;
   float sharpness = 0.f;
   float peak = 1.f;
};

// None if there's nothing to sharpen
inline std::optional<SharpenParams> Parameters(uint32_t width, uint32_t height, float sharpness, float peak)
{
   if (sharpness <= 0.f || !(peak > 0.f))
      return std::nullopt;
   return SharpenParams{float(width), float(height), std::clamp(sharpness, 0.f, 1.f), peak};
}
} // namespace RCAS
} // namespace Effects
} // namespace Luma
