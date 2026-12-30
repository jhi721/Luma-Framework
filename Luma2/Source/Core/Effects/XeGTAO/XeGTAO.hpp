#pragma once
#include <array>
#include <cstdint>

namespace Luma::Effects::XeGTAO {
enum class Quality : uint8_t
{
   Low,
   Medium,
   High,
   VeryHigh,
   Ultra
};
enum class Mode : uint8_t
{
   XeGTAO,
   GTVBAO
};
enum class DepthUnpack : uint8_t
{
   NDC,
   Linear
};

struct Params
{
   // Full resolution, at least 16 x 16 for the five-mip depth pyramid.
   uint32_t width = 0, height = 0;
   // Positive view Z. Use SetFov or supply the UV-to-view transform directly for an off-center projection.
   std::array<float, 2> ndc_to_view_mul = {2, -2}, ndc_to_view_add = {-1, 1};
   // NDC is D3D device depth in [0,1]. Linear inputs and effect_radius use the same view-space units.
   float clip_near = 0.1f, clip_far = 1000.f;
   bool reversed_depth = false;
   DepthUnpack depth_unpack = DepthUnpack::NDC;
   float effect_radius = 0.5f, radius_multiplier = 1.457f, falloff_range = 0.615f, final_value_power = 1.5f;
   float denoise_blur_beta = 1.2f, sample_distribution_power = 2.f, thin_occluder_compensation = 0.f;
   float gtvbao_thickness = 0.2f; // Behind each depth sample, of effect_radius * radius_multiplier
   // Pixels nearer than near_radius_depth (view Z) have near_radius in place of effect_radius: a first person model, say, that is given depths in
   // front of the near plane. They don't occlude the pixels behind that depth. 0: none.
   float near_radius_depth = 0.f, near_radius = 0.f;
   Quality quality = Quality::Medium; // Of the noise, not of the strength. With Temporal each has fewer slices (XeGTAOModule.hpp's GetSlices).
   Mode mode = Mode::XeGTAO;
   uint32_t denoise_passes = 2; // 0 resolves without spatial filtering. 1 is enough with Temporal, and keeps more detail.
   uint32_t noise_index = 0; // Advance once per frame with Temporal, and leave it alone without: an upscaler keeps much of a changing noise.
   void SetFov(float vertical_radians, float aspect);
};

// Draw's own history, for a noise that nothing after it averages. It's kept from one Draw to the next: Params::noise_index has to grow by one from
// each to the next, or `reset` be set. View space is Params': x and y as ndc_to_view_* gives them, positive Z. ndc_to_view_add may have the
// projection's jitter in it: the history doesn't follow it.
struct Temporal
{
   std::array<float, 12> view_to_previous = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}; // Rows, of column vectors: where a point was in the last frame's view
   std::array<float, 2> previous_ndc_to_view_mul = {}; // The last frame's Params
   // The last frame's Params::width and height, for a history that goes on at another size. 0: the same as this one's. Vulkan only, elsewhere it restarts.
   std::array<uint32_t, 2> previous_size = {};
   float history_weight = 0.94f; // What it grows to while it fits, in [0, 1). Up to 0.968: a pixel counts no more than 31 frames.
   // How far from its 3x3 neighbors' mean the history may be, in their deviations. More shimmers less on fine normal maps, where nothing after it
   // averages the frames, and keeps the occlusion of what has moved away for longer.
   float history_deviations = 1.f;
   bool reset = false; // After a cut, or anything else that the last frame's occlusion isn't of
};

// The constant buffer of a game's own AO history pass, "Includes/Effects/XeGTAOTemporal.hlsl" (at XE_GTAO_TEMPORAL_CB_REGISTER)
struct TemporalConstants
{
   std::array<float, 16> reprojection = {}; // Row major, current clip space to the previous frame's (column vectors)
   std::array<float, 2> jitter_ndc = {}; // This frame's projection jitter
   float history_weight = 0.f; // 0 restarts the history
   float padding = 0.f;
};

static_assert(sizeof(TemporalConstants) == 80);
} // namespace Luma::Effects::XeGTAO
