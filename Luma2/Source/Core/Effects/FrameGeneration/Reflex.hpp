#pragma once

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <sl.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#endif

namespace Luma {
namespace Effects {
namespace FG {
namespace Reflex {
struct State
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   PFun_slReflexSetOptions* set_options = nullptr;
   PFun_slReflexSleep* sleep = nullptr;
   PFun_slReflexGetState* get_state = nullptr;
   PFun_slPCLSetMarker* set_marker = nullptr;
   sl::FrameToken* token = nullptr;
   uint32_t frame_index = 0;
#endif
   std::optional<LowLatencyMode> applied_mode;
   uint32_t other_sleeps_seen = 0;
   std::optional<LowLatencyMode> failed_mode; // Logged once per mode
};

bool Load(State& state, bool vulkan = false);
// Reflex off (Streamline stays initialized)
void Unload(State& state);
bool SetMode(State& state, LowLatencyMode mode);
// The frame's simulation and render submission end, and its present starts
void MarkPresentStart(State& state, uint64_t frame_id);
void MarkPresentEnd(State& state, uint64_t frame_id);
// Before the next frame (`frame_id`): Reflex's sleep when it's on, then its simulation start
void Sleep(State& state, uint64_t frame_id);
// The average of the last frames from their simulation start to the GPU's end, 0 when it isn't known. Not while another thread changes the mode or sleeps.
double GetLatencyMs(const State& state);
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
const sl::FrameToken* GetFrameToken(State& state, uint64_t frame_id);
#endif
} // namespace Reflex
} // namespace FG
} // namespace Effects
} // namespace Luma
