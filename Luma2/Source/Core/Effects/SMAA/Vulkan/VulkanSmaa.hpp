#pragma once

#include "Effects/SMAA/Smaa.hpp"
#include "Resources/Resources.hpp"

namespace Luma {
namespace Effects {
namespace SMAA {
namespace Vulkan {
using Resources::Database::Vulkan::Image;

// D3D11's optional T2x passes: the game's phase-dependent weights and velocity-aware blend shaders, which read "smaa_velocity" in the blend
struct TemporalInputs
{
   uint64_t weights_shader = 0;
   uint64_t blend_shader = 0;
   Image velocity;
   float subsample = 0.f;
};

// Enable Game::Options::smaa. Full-size, single-sample images, `source` distinct from `target`: a color target, the game's (FindBoundTarget) or a
// managed texture. All stay in their layouts.
// Edge detection wants perceptual color. For linear/HDR blending supply a gamma copy as edge_source.
// Predication optionally raises the threshold away from depth discontinuities.
bool Draw(VkCommandBuffer command_buffer, const Image& source, const Image& target, const Options& options = {}, const Image& edge_source = {},
   const Image& predication = {}, const TemporalInputs& temporal = {});

struct T2xInputs
{
   // Full size, unjittered: in pixels, from this frame's position to the previous one's (Features::t2x_uv_velocity: in UV space)
   Image velocity;
   // SMAA.hlsl's subsample index for this frame's jitter phase (1 or 2), 0 for a frame without jitter
   float subsample = 0.f;
   // The previous frame was resolved too, and nothing cut since. Otherwise this frame is its own history.
   bool history_valid = false;
};

// SMAA T2x with Core's shaders and history (Features::t2x): Draw's passes, then this frame blended with the reprojected previous one
// into `target`, alpha 1. The scene has to alternate between two jitter phases. Once per frame. False without a resolved frame.
bool DrawT2x(VkCommandBuffer command_buffer, const Image& source, const Image& target, const T2xInputs& inputs, const Options& options = {},
   const Image& edge_source = {}, const Image& predication = {});
void ReleaseDeviceObjects(VkDevice device);
} // namespace Vulkan
} // namespace SMAA
} // namespace Effects
} // namespace Luma
