#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "Shaders/ShaderOutputClamp.hpp"

namespace Luma {
namespace Shaders {
namespace Patching {
// ClampOutput0 for a SPIR-V module: what its pixel shaders write to `locations`, a bit for each
std::optional<std::vector<uint32_t>> ClampSpirvOutput0(std::span<const uint32_t> words, OutputClamp clamp, uint32_t components, uint32_t locations = 1);
// How a draw's color covers what's behind it, and so its masks: x the reactivity, y the transparency & composition. T is max(r, g, b) tonemapped.
enum class ReactiveMask : uint8_t
{
   Alpha, // SRC_ALPHA / ONE_MINUS_SRC_ALPHA: both the alpha
   Additive, // SRC_ALPHA / ONE: T times the alpha, and 0
   AdditiveOne, // ONE / ONE: T, and 0
   Premultiplied, // ONE / ONE_MINUS_SRC_ALPHA: the larger one of T and the alpha, and the alpha
};

// The masks of a blended draw in place of its color, as D3D11's Patch::PatchPixelShaderReactive writes them. Nothing for a shader without a float4 at
// location 0.
std::optional<std::vector<uint32_t>> WriteSpirvReactiveMask(std::span<const uint32_t> words, ReactiveMask mask);
// The motion vector of an alpha blended draw in place of its color, from the positions that AddSpirvMotionVectors's `keep_outputs` writes from `location` on. Its
// alpha is what it's blended by, as D3D11's Patch::ReactiveMode::AlphaMotionVectors has it: from 0 at 0.4 to 1 at 0.6 of the color's.
std::optional<std::vector<uint32_t>> WriteSpirvBlendedMotionVector(std::span<const uint32_t> words, uint32_t location);
} // namespace Patching
} // namespace Shaders
} // namespace Luma
