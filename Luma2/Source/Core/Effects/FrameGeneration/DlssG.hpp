#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <sl_dlss_g.h>
#endif

namespace Luma {
namespace Effects {
namespace FG {
// DLSS-G through Streamline, whatever the API: its options, its frame's constants and tags, and what it reports
namespace DlssG {
struct State
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   PFun_slDLSSGSetOptions* set_options = nullptr;
   PFun_slDLSSGGetState* get_state = nullptr;
#endif
   Capabilities capabilities;
   uint32_t min_dimension = 0;
   uint32_t applied_generated_frames = 0;
   std::optional<bool> applied_enabled;
   bool dynamic_resolution = false;
   bool applied_dynamic_resolution = false;
   // With both the image without the UI and the UI tagged: DLSS-G interpolates them apart. With the first one alone it still distorts the UI's edges.
   bool recompose_ui = false;
   bool applied_recompose_ui = false;
   DebugView applied_debug_view = DebugView::Off;
   // Vulkan only: DLSS-G doesn't block the queue that presents, so the next writes to the inputs have to wait for PresentStatus::inputs_ready
   bool keeps_queue_free = false;
   uint32_t last_error = 0;
   bool reset = true;
   // Why this frame doesn't generate (null when it does), and the reason last logged
   const char* idle_reason = nullptr;
   std::string logged_idle_reason;
};

struct PresentStatus
{
   uint32_t frames = 0;
   uint32_t status = 0;
   // An ID3D12Fence or a timeline VkSemaphore: DLSS-G has read the frame's inputs at the value
   void* inputs_ready = nullptr;
   uint64_t inputs_value = 0;
};

// After Streamline has its device
bool Load(State& state);
// Again once there's a swapchain
void UpdateCapabilities(State& state);
bool Configure(State& state, const Config& config);
// Configure for a frame, and what DLSS-G does in it: when it refuses the options, it goes on with the last ones
Config ConfigureFrame(State& state, Config config);
// Off, without retaining its resources
bool TurnOff(State& state);

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
// The frame's camera. False, with the reason in the state, when DLSS-G can't run with these inputs: its tags are then null ones.
bool SetConstants(State& state, const sl::FrameToken& token, const FrameConstants& frame, bool has_inputs, Math::uint2 swapchain_size);
// Every tag of the frame, `valid` when SetConstants was. Returns whether DLSS-G can generate from them.
bool SetTags(State& state, const sl::FrameToken& token, std::span<const sl::ResourceTag> tags, void* command_list, bool valid);
#endif

std::optional<PresentStatus> GetPresentStatus(State& state);
// After the present: logs when the reason DLSS-G doesn't generate changes (`state.idle_reason`, or Streamline's own count and status)
void LogGenerating(State& state, const std::optional<PresentStatus>& status, HWND window);
} // namespace DlssG
} // namespace FG
} // namespace Effects
} // namespace Luma
