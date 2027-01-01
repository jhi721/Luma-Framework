#pragma once

// What Luma makes of the ray traced reflections
namespace DoomEternal {
struct RayRequest
{
   bool is_traced = false; // The last frames had them, and the engine's variables are known
   bool can_patch = false; // The ray shaders have Luma's changes
   bool full_size = false; // The user's setting
   bool rough = false; // The user's setting
};

struct RayPlan
{
   bool full_size = false; // A ray for each pixel, without the game's temporal upscale and its screen space reflections, which have no distances
   bool rough = false; // Rougher surfaces too (GetMinSmoothness), with the blur by the roughness. Never without it: they would be mirrors.
};

constexpr RayPlan MakeRayPlan(const RayRequest& request)
{
   const bool full_size = request.is_traced && request.full_size;
   return {.full_size = full_size, .rough = full_size && request.can_patch && request.rough};
}

// The smoothness from which on surfaces have reflections, for rougher ones too. The game's is 0.58 or 0.65. A lower one of the player's stays,
// down to 0, as MakeBlurPasses() takes none below it.
constexpr float GetMinSmoothness(float players)
{
   return players < 0.4f ? (players > 0.f ? players : 0.f) : 0.4f;
}
} // namespace DoomEternal
