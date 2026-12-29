#pragma once

#include "Effects/LowLatency/LowLatency.hpp"
#include "Effects/LowLatency/ReflexSession.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
// Who else can lower the latency of the frame being presented
struct PresentConditions
{
   bool fg_owns_latency = false; // The provider's Reflex or XeLL, on the game's own D3D12 swapchain
   bool native_fg = false; // The game's, which comes with its own
   bool via_d3d12_proxy = false; // A D3D11 game: the driver sees neither its presents nor its work on the proxy's queue
   bool xell_on_nvidia = false; // Generating with XeSS-FG, and Luma waits after the present
   bool force_pacer = false; // Development
};

struct Plan
{
   bool runs_reflex = false;
   bool paces = false;
};

// At most one of Luma's sleeps runs per frame: two add up
constexpr Plan GetPlan(const PresentConditions& conditions, ReflexState reflex, Mode mode)
{
   if (conditions.fg_owns_latency || conditions.native_fg)
      return {};
   // XeLL already does it there: Luma's sleep on top of it cost 5 % of the frame rate for 0.5 ms on an RTX card, but saved 24 ms on an AMD one.
   // Before the game's input (StartGameFrame) it costs no frame rate on the RTX card, where XeLL hardly sleeps: it doesn't see a Vulkan game's work.
   if (conditions.via_d3d12_proxy)
      return {.paces = mode != Mode::Off && (!conditions.xell_on_nvidia || conditions.force_pacer)};
   const bool replaces_reflex = reflex == ReflexState::Unsupported || (conditions.force_pacer && !IsFinal(reflex));
   return {.runs_reflex = true, .paces = replaces_reflex && mode != Mode::Off};
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
