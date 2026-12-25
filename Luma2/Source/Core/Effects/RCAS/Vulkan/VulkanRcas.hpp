#pragma once

#include "Resources/Resources.hpp"

namespace Luma {
namespace Effects {
namespace RCAS {
namespace Vulkan {
using Resources::Database::Vulkan::Image;

// sharpness is in [0, 1]. peak is the top of the source's range, which limits the overshoot. `target` is a color target of the source's size,
// the game's (FindBoundTarget) or a managed texture. Both stay in their layouts.
bool Draw(VkCommandBuffer command_buffer, const Image& source, const Image& target, float sharpness, float peak = 1.f);
} // namespace Vulkan
} // namespace RCAS
} // namespace Effects
} // namespace Luma
