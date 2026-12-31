#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "Common/Math.hpp"

// Luma's 16 bit images in place of the game's: the scene, from the upscaler through the motion blur to the tonemap, and the canvas, from there to
// the final pass. The game's are R11G11B10_FLOAT, which Core upgrades where it can. Which tonemaps Luma can draw itself, and which passes may read Luma's image.
namespace Doom {
using Luma::Math::float4;
using Luma::Math::uint2;

// The tonemap's two constant buffers, then Luma's row: "Luma_DOOM_Tonemap.hlsl"'s constant buffer
struct TonemapInputs
{
   std::array<float4, 33> high; // Rows as in "Includes/TonemapPass.hlsl"
   std::array<float4, 7> low;
   float4 exposure_scale = {.x = 1.f}; // The vertex shader's factor
};

static_assert(sizeof(TonemapInputs) == 41 * 16);

// Whether the view starts at the target's corner
constexpr bool StartsAtCorner(const TonemapInputs& inputs)
{
   return inputs.high[0].x == 0.f && inputs.high[0].y == 0.f;
}

// Not where an effect is on whose textures need samplers that Luma's passes don't have, nor for a view that doesn't start at the target's
// corner. The shader leaves these effects out.
constexpr bool CanDrawTonemap(const TonemapInputs& inputs)
{
   const auto& rows = inputs.high;
   const bool power_up = rows[6].w != 0.f;
   const bool overlays = rows[9].z > 0.f || rows[11].z > 0.f;
   const bool visions = rows[13].x > 0.f || rows[14].x == 1.f || rows[20].x > 0.f;
   const bool interference = rows[21].x > 0.f;
   return !power_up && !overlays && !visions && !interference && StartsAtCorner(inputs);
}

// The part of the targets the game draws, from its resolution scale. Whole for a scale that makes no sense.
inline uint2 GetScaledSize(uint2 size, const float4& resolution_scale)
{
   const auto scale = [](uint32_t length, float factor) { return factor > 0.f && factor < 1.f ? std::clamp(uint32_t(std::ceil(float(length) * factor)), 1u, length) : length; };
   return {scale(size.x, resolution_scale.x), scale(size.y, resolution_scale.y)};
}

// Whether a pass of the game's fills its target: a pixel's position to the UV of the whole image
inline bool CoversTarget(const float4& position_to_uv, uint2 size)
{
   constexpr float TOLERANCE = 1e-3f;
   const float right = position_to_uv.x + position_to_uv.z * float(size.x), bottom = position_to_uv.y + position_to_uv.w * float(size.y);
   return std::abs(position_to_uv.x) < TOLERANCE && std::abs(position_to_uv.y) < TOLERANCE && std::abs(right - 1.f) < TOLERANCE && std::abs(bottom - 1.f) < TOLERANCE;
}

// 0 high, 1 medium, 2 low: `hashes` has a pair for each, NVIDIA's and AMD's, as pixel shaders and then as compute shaders
constexpr size_t GetBlurQuality(std::span<const uint32_t, 12> hashes, uint32_t hash)
{
   return size_t(std::ranges::find(hashes, hash) - hashes.begin()) / 2 % 3;
}

// What a pass of Luma's wrote twice, for the next one. Images by their handles.
struct ImageTwin
{
   uint64_t luma_image = 0;
   uint64_t game_image = 0; // The game's own target with the same color: a canvas dithered, a scene rounded
   uint2 size;
   uint64_t frame = 0;
   bool dispatch = false;
};

// Whether a pass can read Luma's image instead of the one that the game bound, both in `bound` with this pass: only if the last pass wrote both, so
// that they hold the same frame, and Luma's texture is still the one it drew to
constexpr bool IsTwinOf(const std::optional<ImageTwin>& drawn, const ImageTwin& bound)
{
   // A present may come between the two passes while the next frame is recorded. A draw and a dispatch may be on queues without an order.
   constexpr uint64_t MAX_GAP = 1;
   return drawn && drawn->luma_image == bound.luma_image && drawn->game_image == bound.game_image && drawn->size == bound.size && drawn->dispatch == bound.dispatch &&
      bound.frame >= drawn->frame && bound.frame - drawn->frame <= MAX_GAP;
}

// Why a frame's tonemap read the game's own scene
enum class SceneFallback : uint8_t
{
   None,
   NoUpscaler,
   Off,
   Asynchronous,
   Blurred,
   OtherImage,
   Inputs,
   Failed,
   Count,
};

inline constexpr auto SCENE_FALLBACK_NAMES = std::to_array<std::string_view>({"none", "the game's TAA, or none", "off", "asynchronous post process", "the game blurs it after the TAA", "a pass reads another image", "the motion blur's inputs", "a pass failed"});
static_assert(SCENE_FALLBACK_NAMES.size() == size_t(SceneFallback::Count));

// Before the upscaler's image is kept. `synchronous`: what the engine says of its post process, if Luma knows. An asynchronous one is recorded for
// a queue without an order to this one, or reads the last frame's scene, which Luma's textures don't keep.
constexpr SceneFallback FindSceneFallback(bool enabled, std::optional<bool> synchronous, bool dispatch)
{
   if (!enabled)
      return SceneFallback::Off;
   return synchronous.value_or(!dispatch) ? SceneFallback::None : SceneFallback::Asynchronous;
}

// The frame's scene between the upscaler and the tonemap
struct SceneTwin
{
   std::optional<ImageTwin> drawn; // By the last pass
   SceneFallback fallback = SceneFallback::NoUpscaler;

   constexpr void Keep(const ImageTwin& twin)
   {
      drawn = twin;
      fallback = SceneFallback::None;
   }

   constexpr void Drop(SceneFallback reason)
   {
      drawn.reset();
      fallback = reason;
   }

   constexpr bool Holds(uint64_t game_image) const
   {
      return drawn && drawn->game_image == game_image;
   }
};
} // namespace Doom
