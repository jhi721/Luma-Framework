#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include "Common/Math.hpp"

// What the mod reads from and hooks in RGG's "Old Engine" (Yakuza Kiwami, Yakuza 0 Director's Cut). Known builds of the exes only
// (IsKnownBuild): on any other the mod has no DLAA, motion vectors nor XeGTAO, and Hide Gameplay UI does nothing.
namespace OldEngine {
using Float2 = Luma::Math::float2;

// The phase of the frame the engine records on a thread. They run in id order.
inline constexpr uint32_t PARTICLE_PHASE = 0x13; // Ends with the offscreen particle buffers and their composites
inline constexpr uint32_t POST_EFFECTS_PHASE = 0x17; // The color correct (where the upscaler draws) is its last pass
inline constexpr uint32_t FXAA_PHASE = 0x18;
inline constexpr uint32_t WORLD_UI_PHASE = 0x19; // The world-space HUD, cutscene and menu backgrounds
inline constexpr uint32_t UI_PHASE = 0x1A; // The HUD, menus, messages and screen effects
inline constexpr uint32_t UNKNOWN_PHASE = UINT32_MAX;

// The jitter its projections get, latched at present for a whole frame
struct CameraFrame
{
   bool motion_active = false; // Something needs the camera captured (motion vectors)
   Float2 jitter_pixels = {}; // As applied: +y down
   Float2 jitter_ndc = {};
};

// The last unjittered view and projection of the main camera (row vectors, right handed) and the jitter it got
struct CameraCapture
{
   std::array<float, 16> view = {};
   std::array<float, 16> projection = {};
   Float2 jitter_pixels = {};
   Float2 jitter_ndc = {};
};

// Presenting thread, once
void InstallHooks();
// At the dll's detach
void RemoveHooks();

bool IsKnownBuild();
bool HasProjectionHook();

void SetCameraFrame(const CameraFrame& frame);
CameraFrame GetCameraFrame();
std::optional<CameraCapture> GetCameraCapture();
// The main camera's now, unjittered. Null on an unknown build.
const float* GetMainProjection();

// Of the calling thread. UNKNOWN_PHASE on an unknown build or before the engine set the thread up.
uint32_t GetPhase();
// The calling thread records a screen effect (fade, gradation, noise). The HUD draws with the same shaders.
bool IsInScreenEffect();

// The engine's copies of the constants of the draw the calling thread records, which it flushes right before the draw. They're null
// where there are none.
const float* GetPixelConstants(); // cb9, c_ps_user
const float* GetWorldConstants(); // cb10: bone 0 or a rigid part's world matrix (3x4, row-major), then the other bones
const float* GetCameraConstants(); // cb12, CAMERA_CONSTANTS floats
inline constexpr size_t CAMERA_CONSTANTS = 124;
} // namespace OldEngine
