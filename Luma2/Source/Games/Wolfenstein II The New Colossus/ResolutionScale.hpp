#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include "Common/Math.hpp"

// The scene below the output's size: what Luma asks the engine for, and gives back. The sizes are DOOM (2016)'s, the same engine a version earlier.
namespace Wolfenstein2 {
using Luma::Math::float2;
using Luma::Math::float4;
using Luma::Math::uint2;

constexpr float MIN_RENDER_SCALE = 0.5f; // Of the output's width and height

// About 8 / ratio^2, so that every output pixel gets as many samples as at 100%. The nearest power of two, 8 to 32: the engine masks its frame counter.
inline uint32_t GetScaledJitterPhases(float ratio)
{
   return 8u << std::lround(-2.f * std::log2(std::clamp(ratio, MIN_RENDER_SCALE, 1.f)));
}

// The engine draws the scene to int(size * fraction) pixels and its compute passes to ceil(size * fraction): a fraction with which both are the
// same whole number. Few sizes have none near the ratio, of the displays' only 1366 at 60 to 66%: they are a pixel apart there.
inline float FindFraction(uint32_t size, float ratio)
{
   if (size == 0 || ratio >= 1.f)
      return ratio;
   constexpr uint32_t TRIES = 11; // What the displays' sizes need
   const auto length = uint32_t(float(size) * ratio);
   for (uint32_t pixels = length; pixels > 0 && pixels + TRIES > length; pixels--)
   {
      const float fraction = float(pixels) / float(size);
      for (const float candidate : {fraction, std::nextafter(fraction, 1.f), std::nextafter(fraction, 0.f)})
      {
         if (float(size) * candidate == float(pixels))
            return candidate;
      }
   }
   return ratio;
}

inline float2 FindFractions(uint2 size, float ratio)
{
   return {FindFraction(size.x, ratio), FindFraction(size.y, ratio)};
}

// The scene's size, as the engine truncates it
inline uint2 GetSceneSize(uint2 size, float2 fraction)
{
   return {std::max(uint32_t(float(size.x) * fraction.x), 1u), std::max(uint32_t(float(size.y) * fraction.y), 1u)};
}

// The motion blur's map of the largest vectors, whose tiles are 64x64 pixels: the engine drops a part of one
constexpr uint2 GetTileMapSize(uint2 size)
{
   constexpr uint32_t TILE = 64;
   return {std::max(size.x / TILE, 1u), std::max(size.y / TILE, 1u)};
}

constexpr bool IsScaled(float2 fraction)
{
   return fraction.x != 1.f || fraction.y != 1.f;
}

// The rows X and Y of a view projection, so that (x, -y) / w * 0.5 + 0.5 is times `scale`
constexpr void ScaleProjection(float4* x, float4* y, const float4& w, float2 scale)
{
   const auto change = [&w](float4* row, float factor, float of_w) {
      *row = {row->x * factor + w.x * of_w, row->y * factor + w.y * of_w, row->z * factor + w.z * of_w, row->w * factor + w.w * of_w};
   };
   change(x, scale.x, scale.x - 1.f);
   change(y, scale.y, 1.f - scale.y);
}

inline bool IsFraction(const float4& resolution_scale, float2 fraction)
{
   constexpr float TOLERANCE = 1e-5f; // Under a pixel of any size
   return std::abs(resolution_scale.x - fraction.x) < TOLERANCE && std::abs(resolution_scale.y - fraction.y) < TOLERANCE;
}

// The engine's console variables that Luma writes, for the scale and for frame generation. The resolution scale's own stay the player's: Luma writes what the engine
// makes of them (OnScale).
enum class CVar : uint8_t
{
   AsyncPostProcess,
   ShadingRate, // Only without Luma's number in its place (TakeShadingRate)
   VtBias,
   VtFeedbackBias,
   LightVolumeWidth,
   QueryThreshold,
   DecalFadeStart,
   DecalFadeEnd,
   Count,
};

constexpr size_t CVAR_COUNT = size_t(CVar::Count);
using WantedCVars = std::array<std::optional<float>, CVAR_COUNT>; // None: the engine's own

constexpr float ANY_WIDTH = 65536.f; // Above every output's
constexpr float OWN_BIAS = 1e-5f; // Tells Luma's VtBias from the engine's, which is exactly 0 or -1

struct ScaleTarget
{
   float2 fraction = {1.f, 1.f};
   float ratio_bias = 0.f; // log2 of the ratio
   float mip_bias = 0.f; // The upscaler's, for the textures' mips
   bool adaptive = false; // The fraction changes from frame to frame
   float2 decal_fade; // The engine's own DecalFadeStart and DecalFadeEnd
   float query_threshold = 0.f; // The engine's own QueryThreshold
};

// - Asynchronous, the post process blurs the last frame's TAA image while this frame's is drawn: two frames would share Luma's full size one
// - The shading rates come from the tonemapped image and the G-buffer, pixel by pixel, which have two sizes then
// With an adaptive scale neither comes back at 100%.
// - The volumetric light's volume has the output's size, in cells of 16x16 pixels above LightVolumeWidth (2560) and 8x8 up to it. A scaled scene only uses
//   its corner: at 50% of 3840x2160 a cell is 32x32 pixels of the output, and the shaders' noise in the lookup shows as a grid. 8x8 gives the native
//   size back there. The engine makes the volume again when its size changes, so an adaptive scale keeps it.
// - Virtual textures: the engine writes VtBias itself, once after r_antialiasing or r_taaNegativeLodBiasVT changed. Luma leaves the latter alone, or
//   the engine would write its own bias when Luma's ends. The textures' pages are asked for by the scene's size too.
// - Decals fade out below DecalFadeStart pixels of the scene and are gone at DecalFadeEnd: as many of the output's, or they would leave at half the
//   distance at 50%.
// - Models, lights and areas are drawn if an occlusion query of an earlier frame counted QueryThreshold (4) pixels of the scene, 16 of the output's at 50%.
//   As many of the output's here too, but one at least: with 0 nothing would be culled.
constexpr WantedCVars GetWanted(const ScaleTarget& target)
{
   WantedCVars wanted = {};
   if (target.adaptive || IsScaled(target.fraction))
   {
      wanted[size_t(CVar::AsyncPostProcess)] = wanted[size_t(CVar::ShadingRate)] = 0.f;
      wanted[size_t(CVar::LightVolumeWidth)] = ANY_WIDTH;
   }
   if (IsScaled(target.fraction))
   {
      wanted[size_t(CVar::DecalFadeStart)] = target.decal_fade.x * target.fraction.x;
      wanted[size_t(CVar::DecalFadeEnd)] = target.decal_fade.y * target.fraction.x;
      const auto pixels = float(int32_t(target.query_threshold * target.fraction.x * target.fraction.y + 0.5f));
      wanted[size_t(CVar::QueryThreshold)] = std::min(std::max(pixels, 1.f), target.query_threshold);
   }
   wanted[size_t(CVar::VtBias)] = target.mip_bias + OWN_BIAS;
   wanted[size_t(CVar::VtFeedbackBias)] = target.ratio_bias;
   return wanted;
}

// Writes the engine's variables only when something changed, and gives them back. `Access` reads one (Get) and writes one (Set). One thread.
class ScaleControl
{
public:
   // False if the engine doesn't take one: they are all given back then
   template <typename Access>
   bool Update(Access& access, const WantedCVars& wanted)
   {
      for (size_t i = 0; i < CVAR_COUNT; i++)
      {
         const auto cvar = CVar(i);
         const float current = access.Get(cvar);
         if (!wanted[i])
         {
            if (const auto last = std::exchange(owned[i], std::nullopt); last && current != GetVanilla(*last, current))
               access.Set(cvar, GetVanilla(*last, current));
            continue;
         }
         // What the game wrote over Luma's is the player's, for when Luma's ends
         if (!owned[i])
            owned[i] = Owned{.vanilla = current};
         else
            owned[i]->vanilla = GetVanilla(*owned[i], current);
         owned[i]->written = current;
         if (current == *wanted[i])
            continue;
         access.Set(cvar, *wanted[i]);
         owned[i]->written = access.Get(cvar);
         if (owned[i]->written != *wanted[i])
         {
            Update(access, {});
            return false;
         }
      }
      return true;
   }

   // The engine's own value of one, whether or not Luma's stands in for it
   template <typename Access>
   float GetOwn(const Access& access, CVar cvar) const
   {
      const std::optional<Owned>& last = owned[size_t(cvar)];
      const float current = access.Get(cvar);
      return last ? GetVanilla(*last, current) : current;
   }

private:
   struct Owned
   {
      float vanilla = 0.f;
      float written = 0.f;
   };

   static float GetVanilla(const Owned& last, float current)
   {
      return current != last.written ? current : last.vanilla;
   }

   std::array<std::optional<Owned>, CVAR_COUNT> owned;
};

// The last of the game's images that have something in common. The oldest one makes room for another.
template <size_t COUNT>
class ImageSet
{
public:
   void Set(uint64_t image, bool is_in)
   {
      const auto found = std::ranges::find(images, image);
      if (!is_in)
      {
         if (found != images.end())
            *found = 0;
         return;
      }
      if (image == 0)
         return;
      const auto place = found != images.end() ? found : images.end() - 1;
      *place = image;
      std::rotate(images.begin(), place, place + 1);
   }

   bool Has(uint64_t image) const { return image != 0 && std::ranges::find(images, image) != images.end(); }

private:
   std::array<uint64_t, COUNT> images = {}; // The last set first
};
} // namespace Wolfenstein2
