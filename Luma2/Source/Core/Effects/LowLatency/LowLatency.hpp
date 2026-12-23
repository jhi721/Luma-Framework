#pragma once

#include <cstdint>

namespace Luma {
namespace Effects {
namespace LowLatency {
// The user's choice (Luma.FrameGeneration.LowLatency), in the order of its labels
enum class Mode : uint8_t
{
   Off,
   On,
   OnBoost, // Also keeps an NVIDIA GPU's clocks at their maximum
   Count,
};

// Game::Options::low_latency
struct Options
{
   // Luma's latency reduction for games without their own: NVIDIA Reflex, Luma's frame pacer on other GPUs, and a queue of one frame
   // in D3D11. A game that already runs Reflex is found at runtime and left alone.
   bool enable = true;
};
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
