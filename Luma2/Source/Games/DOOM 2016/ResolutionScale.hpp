#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include "Common/Math.hpp"

// The scene below the output's size: what Luma asks the engine for, and gives back
namespace Doom {
using Luma::Math::float2;
using Luma::Math::float4;
using Luma::Math::uint2;

enum class RenderScale : int32_t
{
   Native,
   Quality,
   Balanced,
   Performance,
   Count,
};

struct ScaleMode
{
   float ratio = 1.f; // Of the output's width and height
   uint32_t jitter_phases = 8; // A power of two: the engine masks its frame counter
};

// About 8 / ratio^2 phases, so that every output pixel gets as many samples as at 100%
constexpr std::array<ScaleMode, size_t(RenderScale::Count)> SCALE_MODES = {{{1.f, 8}, {2.f / 3.f, 16}, {0.58f, 32}, {0.5f, 32}}};

constexpr ScaleMode GetScaleMode(int32_t mode)
{
   return SCALE_MODES[size_t(std::clamp(mode, 0, int32_t(RenderScale::Count) - 1))];
}

// The engine draws the scene to int(size * fraction) pixels and its post process to ceil(size * fraction): a fraction with which both are the
// same whole number. Few sizes, none of a display, have none near the ratio: they are a pixel apart there.
inline float FindFraction(uint32_t size, float ratio)
{
   if (size == 0 || ratio >= 1.f)
      return ratio;
   constexpr uint32_t TRIES = 4;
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

// The engine's console variables that Luma writes while the scene is scaled
enum class CVar : uint8_t
{
   ScaleEnable,
   ScaleX,
   ScaleY,
   NegativeVtBias,
   VtBias,
   VtFeedbackBias,
   AsyncPostProcess,
   Count,
};

constexpr size_t CVAR_COUNT = size_t(CVar::Count);
using CVarValues = std::array<float, CVAR_COUNT>;

struct ScaleTarget
{
   float2 fraction = {1.f, 1.f};
   float bias = 0.f; // log2 of the ratio, for the textures' mips

   bool operator==(const ScaleTarget&) const = default;
};

// - The forced fractions replace the engine's own dynamic resolution, whatever the enabled mode is
// - Virtual textures: the engine writes a bias of -1 in every frame with TSSAA. Without it that is part of Luma's, and their pages are asked for
//   by the scene's size too.
// - The asynchronous post process blurs the last frame's TAA image while this frame's is drawn: two frames would share Luma's full size one
constexpr CVarValues GetWanted(const ScaleTarget& target)
{
   constexpr float VANILLA_VT_BIAS = -1.f;
   return {1.f, target.fraction.x, target.fraction.y, 0.f, VANILLA_VT_BIAS + target.bias, target.bias, 0.f};
}

// Writes the engine's variables only when something changed, and gives them back. `Access` reads one (Get) and writes one (Set). One thread.
class ScaleControl
{
public:
   // None: the engine's own values. False if the engine doesn't take one: they are all given back then.
   template <typename Access>
   bool Update(Access& access, const std::optional<ScaleTarget>& target)
   {
      if (!target)
      {
         Restore(access);
         return true;
      }
      const CVarValues wanted = GetWanted(*target);
      const bool starts = !std::exchange(active, true);
      const CVarValues current = Read(access);
      if (starts)
         saved = current;
      else
         KeepChanges(current);
      for (size_t i = 0; i < CVAR_COUNT; i++)
      {
         written[i] = current[i];
         // The engine writes this one itself, once, after the variable before it changed
         if (current[i] == wanted[i] || (starts && CVar(i) == CVar::VtBias))
            continue;
         access.Set(CVar(i), wanted[i]);
         written[i] = access.Get(CVar(i));
         if (written[i] != wanted[i])
         {
            Restore(access);
            return false;
         }
      }
      return true;
   }

   bool IsActive() const { return active; }

private:
   template <typename Access>
   static CVarValues Read(Access& access)
   {
      CVarValues values;
      for (size_t i = 0; i < CVAR_COUNT; i++)
         values[i] = access.Get(CVar(i));
      return values;
   }

   // What the game's menu or a profile wrote over Luma's: the player's, for when Luma's ends
   void KeepChanges(const CVarValues& current)
   {
      const auto changed = [&](CVar cvar) { return current[size_t(cvar)] != written[size_t(cvar)]; };
      for (size_t i = 0; i < CVAR_COUNT; i++)
      {
         if (changed(CVar(i)) && CVar(i) != CVar::VtBias)
            saved[i] = current[i];
      }
      // The menu writes the three together, the first one maybe with the value it had
      constexpr size_t ENABLE = size_t(CVar::ScaleEnable);
      if (changed(CVar::ScaleX) || changed(CVar::ScaleY))
         saved[ENABLE] = current[ENABLE];
   }

   template <typename Access>
   void Restore(Access& access)
   {
      if (!std::exchange(active, false))
         return;
      for (size_t i = 0; i < CVAR_COUNT; i++)
      {
         if (access.Get(CVar(i)) != saved[i])
            access.Set(CVar(i), saved[i]);
      }
   }

   bool active = false;
   CVarValues saved = {};
   CVarValues written = {};
};

// Which of the game's images hold a full size one though the engine still tells their readers its fraction: the last tonemaps' targets
class FullRangeImages
{
public:
   void Set(uint64_t image, bool full)
   {
      const auto found = std::ranges::find(images, image);
      if (found != images.end())
         *found = full ? image : 0;
      else if (full && image != 0)
         images[next++ % images.size()] = image;
   }

   bool Has(uint64_t image) const { return image != 0 && std::ranges::find(images, image) != images.end(); }

private:
   std::array<uint64_t, 4> images = {};
   size_t next = 0;
};

constexpr bool IsScaled(const float4& resolution_scale)
{
   return resolution_scale.x != 1.f || resolution_scale.y != 1.f;
}

inline bool IsFraction(const float4& resolution_scale, float2 fraction)
{
   constexpr float TOLERANCE = 1e-5f; // Under a pixel of any size
   return std::abs(resolution_scale.x - fraction.x) < TOLERANCE && std::abs(resolution_scale.y - fraction.y) < TOLERANCE;
}

// The final pass's two buffers as the game fills them at 100%
constexpr void MakeFullRange(std::array<std::array<float4, 3>, 2>& constants)
{
   float4& position_to_view_texture = constants[0][0];
   position_to_view_texture.z = 1.f / position_to_view_texture.x;
   position_to_view_texture.w = 1.f / position_to_view_texture.y;
   constants[1][0].x = constants[1][0].y = 1.f;
}
} // namespace Doom
