#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "Shaders/ShaderOutputClamp.hpp"

namespace Luma {
namespace Shaders {
namespace Patching {
// ClampOutput0 for a SPIR-V module: what its pixel shaders write to location 0
std::optional<std::vector<uint32_t>> ClampSpirvOutput0(std::span<const uint32_t> words, OutputClamp clamp, uint32_t components);
} // namespace Patching
} // namespace Shaders
} // namespace Luma
