#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderStages.hpp"

// The trace's "Purple" action on Vulkan. A shader has to fit its pipeline's layout and interface, which a shader of Luma's own can't for every
// pipeline: the game's is changed instead, to write magenta where it writes a color.
namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
// Its pixel shaders' float outputs, before they return: discarded pixels and depth stay. Its compute shaders' writes to float images: buffers may
// hold what other calls run with. The error says why there is nothing to change.
std::expected<std::vector<uint32_t>, std::string> MakePurple(std::span<const uint32_t> words, ShaderStage stage);
// Any thread: the game's shader changed so, made the first time. Null when it can't be, or when the action isn't set for it.
std::shared_ptr<const CompiledShader> GetPurple(const Database::Shader& shader, ShaderStage stage);
// Any thread: whether the action is set for a shader of the game's
bool IsPurple(uint32_t hash);
// Any thread: why the shader doesn't run purple though the action is set. An empty one clears it.
void SetPurpleError(uint32_t hash, std::string error);
std::string GetPurpleError(uint32_t hash);
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
#endif
