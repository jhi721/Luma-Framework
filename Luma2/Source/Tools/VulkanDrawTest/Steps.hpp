#pragma once

#include <cstdint>

// What the test's module does in the next frame, for the app and the module
enum class Step : int
{
   Off, // Luma is off
   Idle, // The events return None
   Passes, // A fullscreen and a compute pass before the hooked draw, for the replaced shader
   After, // The same, after the hooked draw
   Skip,
   Replace, // A pass over a part of the game's target instead of the draw
   Twice, // The hooked draw and dispatch run twice
   Dispatch, // Luma's compute pass writes the game's image instead of its dispatch
   Tags, // The replaced shader reads a copy and a reference of the game's images
   Refusals,
   Resize, // The app makes its swapchain again at another size
   Resized,
   Helpers, // Copy, Scale and the sanitizing passes, read by Check.py
   Bias, // An LOD bias of -1 for the game's anisotropic samplers
   BiasOff, // The upgrades are switched off
   Pushes, // Commands of the module's push constants over the game's
   Query, // The first hooked draw is in an occlusion query: Luma can't leave the pass there
   Async, // The hooked dispatch on a queue without graphics
   Original, // Passes, then the hooked draw with other constants and another image in its set
   Threads, // Command buffers with the hooked draws are recorded on several threads at once
   Last, // Passes again, until the app ends: Check.py reads its frames
   Count,
};

// The shaders the module patches: with each OutputClamp in their creation, with the first one on a job, into something that isn't SPIR-V, and
// with the rules of the upgrades, which change it for good
inline constexpr const char* PATCHED_SHADERS[] = {"SaturatePS", "Unorm8PS", "BlendInputPS", "FloorPS", "AsyncPS", "BrokenPS", "RulePS"};
inline constexpr size_t ASYNC_SHADER = 4, BROKEN_SHADER = 5, RULE_SHADER = 6;

// Of the pass whose subpasses keep each other's targets: its two take turns, and each subpass has a hooked draw
inline constexpr uint32_t KEPT_SUBPASSES = 3;
// Of Step::Threads
inline constexpr uint32_t RECORDING_THREADS = 4, RECORDED_SCENES = 8; // Command buffers, and passes on each

// Of Luma's pool of temporaries
struct TransientStats
{
   uint32_t textures = 0;
   uint64_t bytes = 0;
   uint64_t hits = 0;
   uint64_t misses = 0;
   uint32_t kept_textures = 0; // The other ones
};

constexpr uint32_t IDLE_FRAMES = 8; // Presents until the textures nothing uses are released, in UploadTest.cpp
