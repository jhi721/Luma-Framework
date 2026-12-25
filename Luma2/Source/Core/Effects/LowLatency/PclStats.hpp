#pragma once

#include <cstdint>

#include <Windows.h>

#include "Effects/LowLatency/ReflexSession.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
// PC Latency stats ("PCLStats"): Luma's markers again as ETW events, plus a ping message posted to the game's window that the frame
// handling it marks. FrameView and the NVIDIA App overlay need both to measure the PC latency, the driver doesn't pass its markers
// on. Provider, event and field names and the ping as in NVIDIA's pclstats.h (Reflex SDK, Streamline). Only while Luma owns Reflex: a
// game or tool with its own Reflex has its own PCLStats, two would mix their events.
namespace PclStats {
// Shared by the devices whose frames Luma marks: each Start needs a Stop. `window` is the game's, for the ping.
void Start(HWND window);
void Stop();
void Mark(ReflexMarker marker, uint64_t frame_id);
// Whether the ping arrived since the last call
bool TakePing();
} // namespace PclStats
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
