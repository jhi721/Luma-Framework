#pragma once

#include <string_view>

#include "Settings/Settings.hpp"

namespace Luma {
namespace Shaders {
namespace Keys {
inline constexpr Settings::Id<bool> AUTO_COMPILE = {"Luma.Shaders.AutoCompile"};

// Development and Test builds: writes the game's shaders to Luma/Shaders/Dump
inline constexpr Settings::Id<bool> DUMP_SHADERS = {"Development.Shaders.Dump"};
} // namespace Keys

namespace Patching {
namespace GlobalRecipes {
// D3D's in SM5, Vulkan's in SPIRV
inline constexpr std::string_view REMOVE_OUTPUT_SATURATE = "Global/PS/remove_output_saturate.recipe.yml";
} // namespace GlobalRecipes
} // namespace Patching
} // namespace Shaders
} // namespace Luma
