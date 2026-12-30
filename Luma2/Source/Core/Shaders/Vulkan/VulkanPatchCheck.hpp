#pragma once

#include <cstdint>
#include <span>
#include <string>

#include "Hooks/Vulkan/VulkanShaderSupport.hpp"

namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
struct PatchedShader
{
   std::span<const uint8_t> original;
   std::span<const uint8_t> patched;
   // Those the recipes added, by their names
   std::span<const std::string> capabilities;
   std::span<const std::string> extensions;
};

// Why the game's pipelines can't have the patched shader in the original's place, a line for each reason: the device lacks what it needs, or
// Luma or the rest of the pipeline can't give it what it reads. Empty when they can. Only what the original doesn't do already counts.
std::string CheckPatch(const Hooks::Vulkan::ShaderSupport& support, const PatchedShader& shader);
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
