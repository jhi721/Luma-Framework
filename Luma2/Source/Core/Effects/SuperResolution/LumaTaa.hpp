#pragma once

#include <array>
#include <cstdint>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"

// Luma TAA ("Core/Luma_TAA.hlsl"): temporal anti-aliasing, at native resolution or upscaling, on any GPU and without an SDK (it also
// runs in the game's process on Win32, not through the SR bridge). Shared by both APIs: what a draw needs that isn't a native object.
namespace Luma::Effects::SR::LumaTaa {
// Halton(2, 3) phases at native resolution. Must match "TAA_JITTER_PHASES" in the shader.
inline constexpr uint32_t JITTER_PHASES = 8;
// From Medium quality the lock texture also keeps each pixel's farthest depth, in 32 bits
inline constexpr uint32_t MEDIUM_QUALITY = 1;
// From High quality the history is kept at 2x2 the render resolution ("TAA_HISTORY_2X")
inline constexpr uint32_t HISTORY_2X_QUALITY = 2;
inline constexpr uint32_t QUALITY_COUNT = 3;
// The repeated sample check reads the sample of a jitter period ago and the previous draw's, and writes this draw's
inline constexpr uint32_t SAMPLE_TEXTURES = JITTER_PHASES + 1;
// An entry of the history resurrection layer: the color as 3 halves and a depth
inline constexpr uint32_t RESURRECTION_STRIDE = 2 * sizeof(uint32_t);
// The shader's registers: t0-t7, u0-u4
inline constexpr uint32_t SRV_COUNT = 8;
inline constexpr uint32_t UAV_COUNT = 5;
inline constexpr uint32_t RESURRECTION_UAV = 2;

// Mirrors "LumaTAAData" in "Core/Luma_TAA.hlsl"
struct alignas(16) Constants
{
   Math::float2 render_resolution;
   Math::float2 inv_render_resolution;
   Math::float2 motion_vector_scale;
   Math::float2 depth_near_far;
   uint32_t flags;
   // Offset of this frame's sample from the pixel center, in pixels (the opposite of "DrawParams" jitter)
   Math::float2 jitter;
   uint32_t frame_index;
   Math::float2 output_resolution;
   Math::float2 inv_output_resolution;
};

static_assert(sizeof(Constants) == 64);

// What the draws leave for the next ones, besides the textures
struct History
{
   // Counts the draws. The history and lock textures alternate on its low bit.
   uint32_t frame_index = 0;
   bool valid = false;
   // The jitter of the last period's draws. The repeated sample check needs it to repeat, which a game's own jitter may never do.
   std::array<Math::float2, JITTER_PHASES> period_jitters = {};

   uint32_t GetWriteIndex() const { return frame_index & 1; }

   // The sample texture written `draws_ago` draws ago, 0 is this draw's
   uint32_t GetSampleIndex(uint32_t draws_ago) const { return (frame_index + SAMPLE_TEXTURES - draws_ago) % SAMPLE_TEXTURES; }
};

// Init only, before Shaders::Start
void RegisterShaders();

// Not for a render resolution above the output's
bool Supports(const SettingsData& settings);
// Whether the draw's render resolution is one the settings announced
bool Supports(const SettingsData& settings, const DrawParams& params);
// Whether the textures of `a`, and what the draws left in them, are still good for `b`. Upscaling keeps everything at the output
// resolution, so only the render resolution may differ.
bool SharesResources(const SettingsData& a, const SettingsData& b);
bool HasHistory2x(const SettingsData& settings);
bool HasResurrection(const SettingsData& settings);
bool HasRepeatCheck(const SettingsData& settings);
uint64_t GetShaderHash(const SettingsData& settings);
// All that GetShaderHash can give for a quality
std::array<uint64_t, 3> GetShaderHashes(uint32_t quality);
int ComputeJitterPhases(const SettingsData& settings);

// Records the draw's jitter: once per draw, FinishDraw after it
Constants BeginDraw(History& history, const SettingsData& settings, const DrawParams& params, bool reactive_mask);
void FinishDraw(History& history);
} // namespace Luma::Effects::SR::LumaTaa
