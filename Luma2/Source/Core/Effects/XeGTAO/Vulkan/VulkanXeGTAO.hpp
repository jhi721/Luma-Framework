#pragma once

#include "Effects/XeGTAO/XeGTAO.hpp"
#include "Resources/Resources.hpp"

namespace Luma::Effects::XeGTAO::Vulkan {
using Resources::Database::Vulkan::Image;

// Enable Game::Options::xegtao. On a graphics or a compute queue, always the same one. Full-size single-sample images: `depth` is a depth image (its
// stencil isn't read) or a color copy of one, `output` a distinct scalar float/UNORM image made with VK_IMAGE_USAGE_STORAGE_BIT, the game's or a
// managed texture. Optional normals are signed unit XYZ in view space. All stay in their layouts.
// The first row of the images is the top of the view: flip ndc_to_view_mul's and ndc_to_view_add's y for a game that renders it at the bottom.
bool Draw(VkCommandBuffer command_buffer, const Image& depth, const Image& output, const Params& params, const Image& normals = {});
} // namespace Luma::Effects::XeGTAO::Vulkan
