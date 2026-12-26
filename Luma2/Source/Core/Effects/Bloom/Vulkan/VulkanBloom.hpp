#pragma once

#include "Draw/Draw.hpp"
#include "Effects/Bloom/Bloom.hpp"

namespace Luma::Effects::Bloom::Vulkan {
using Resources::Database::Vulkan::Image;

// Enable Game::Options::bloom. `source` is a single-sample image, `target` a distinct color target, the game's (FindBoundTarget) or a managed
// texture. Both stay in their layouts. `result` is the pyramid's managed texture, which the next invocation may overwrite.
// The game's own buffers can't stay bound for a custom prefilter_shader: `prefilter_inputs` has what it
// reads instead, its constants from ReadBoundCBuffer or GetPushConstants.
bool GeneratePyramid(VkCommandBuffer command_buffer, const Image& source, Image& result, const Params& params = {}, const Luma::Draw::Vulkan::Inputs& prefilter_inputs = {});
bool Draw(VkCommandBuffer command_buffer, const Image& source, const Image& target, const Params& params = {}, const Luma::Draw::Vulkan::Inputs& prefilter_inputs = {});
} // namespace Luma::Effects::Bloom::Vulkan
