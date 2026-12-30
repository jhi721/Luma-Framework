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

// For a Vulkan game that reads its input on another thread than the one that presents, up to a frame ahead of it: called once per frame on the
// thread that reads it, right before that and with no lock held that presenting needs. The waits that lower the latency and limit the frame rate
// (Luma's and frame generation's) then run in here, and not after the present, which is after that input. It returns at once when there is nothing
// to wait for, and never waits for a present.
// The present waits again for every frame without a call: loading screens, videos. A frame can be given up without a present, but not begin more
// than one frame ahead of the presented one. Any other game doesn't need it: there the frame starts after the present. Without effect on D3D.
void StartGameFrame();
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
