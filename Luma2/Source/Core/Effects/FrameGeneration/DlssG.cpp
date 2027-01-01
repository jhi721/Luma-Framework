#include "Effects/FrameGeneration/DlssG.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <algorithm>
#include <format>
#include <utility>

#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"
#include "Effects/FrameGeneration/StreamlineRuntime.hpp"
#include "Log/Log.hpp"
#endif

namespace Luma {
namespace Effects {
namespace FG {
namespace DlssG {
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
namespace {
const sl::ViewportHandle VIEWPORT{0u};

void Warn(State& state, const char* operation, uint32_t result)
{
   if (std::exchange(state.last_error, result) != result)
      Log::Warning("FG DLSS-G: {} ({})", operation, result);
}
} // namespace
#endif

bool Load([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   state.set_options = Streamline::GetFeatureFunction<PFun_slDLSSGSetOptions>(sl::kFeatureDLSS_G, "slDLSSGSetOptions");
   state.get_state = Streamline::GetFeatureFunction<PFun_slDLSSGGetState>(sl::kFeatureDLSS_G, "slDLSSGGetState");
   if (!state.set_options || !state.get_state)
      return false;
   state.capabilities.version = std::format("Streamline {}.{}.{}", SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);
   UpdateCapabilities(state);
   return true;
#else
   return false;
#endif
}

void UpdateCapabilities([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   sl::DLSSGState info;
   if (state.get_state(VIEWPORT, info, nullptr) != sl::Result::eOk)
      return;
   state.min_dimension = info.minWidthOrHeight;
   state.capabilities.max_generated_frames = std::clamp(info.numFramesToGenerateMax, 1u, 5u);
#endif
}

bool Configure([[maybe_unused]] State& state, [[maybe_unused]] const Config& config)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   const uint32_t frames = ClampGeneratedFrames(config.generated_frames, state.capabilities);
   bool recompose_ui = state.recompose_ui;
#if DEVELOPMENT
   recompose_ui = recompose_ui && Settings::Get(Keys::FG_DLSS_G_RECOMPOSE_UI);
#endif
   if (state.applied_enabled == config.generate && state.applied_generated_frames == frames &&
      state.applied_dynamic_resolution == state.dynamic_resolution && state.applied_recompose_ui == recompose_ui && state.applied_debug_view == config.debug_view)
      return true;
   sl::DLSSGOptions options;
   options.mode = config.generate ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
   options.numFramesToGenerate = frames;
   options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
   if (state.dynamic_resolution)
      options.flags |= sl::DLSSGFlags::eDynamicResolutionEnabled;
   options.enableUserInterfaceRecomposition = recompose_ui ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   if (state.keeps_queue_free)
      options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockNoClientQueues;
   if (config.debug_view == DebugView::GeneratedOnly)
      options.flags |= sl::DLSSGFlags::eShowOnlyInterpolatedFrame;
   if (const sl::Result result = state.set_options(VIEWPORT, options); result != sl::Result::eOk)
   {
      Warn(state, "slDLSSGSetOptions", uint32_t(result));
      return false;
   }
   state.applied_enabled = config.generate;
   state.applied_generated_frames = frames;
   state.applied_dynamic_resolution = state.dynamic_resolution;
   state.applied_recompose_ui = recompose_ui;
   state.applied_debug_view = config.debug_view;
   return true;
#else
   return false;
#endif
}

Config ConfigureFrame(State& state, Config config)
{
   if (Configure(state, config))
      return config;
   config.generate = config.generate && state.applied_enabled.value_or(false);
   config.generated_frames = state.applied_generated_frames;
   if (!config.generate)
      state.idle_reason = "slDLSSGSetOptions failed";
   return config;
}

bool TurnOff([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   if (!state.set_options)
      return true;
   sl::DLSSGOptions options;
   options.mode = sl::DLSSGMode::eOff;
   if (state.keeps_queue_free)
      options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockNoClientQueues;
   if (const sl::Result result = state.set_options(VIEWPORT, options); result != sl::Result::eOk)
   {
      Log::Warning("FG DLSS-G: slDLSSGSetOptions off failed ({})", int(result));
      return false;
   }
   state.applied_enabled.reset();
#endif
   return true;
}

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
bool SetConstants(State& state, const sl::FrameToken& token, const FrameConstants& frame, bool has_inputs, Math::uint2 swapchain_size)
{
   state.dynamic_resolution = frame.dynamic_resolution;
   if (!has_inputs)
      state.idle_reason = "no depth or motion vectors";
   else if (frame.render_size.x <= 1 || frame.render_size.y <= 1)
      state.idle_reason = "no render size";
   else if (std::min(swapchain_size.x, swapchain_size.y) < std::max(state.min_dimension, 1u))
      state.idle_reason = "the swapchain is below DLSS-G's minimum size";
   else if (const sl::Result result = Streamline::GetApi().set_constants(Streamline::BuildConstants(frame, state.reset), token, VIEWPORT);
      result != sl::Result::eOk)
   {
      Warn(state, "slSetConstants", uint32_t(result));
      state.idle_reason = "slSetConstants failed";
   }
   else
      return true;
   return false;
}

bool SetTags(State& state, const sl::FrameToken& token, std::span<const sl::ResourceTag> tags, void* command_list, bool valid)
{
   if (const sl::Result result = Streamline::GetApi().set_tags(token, VIEWPORT, tags.data(), uint32_t(tags.size()), command_list); result != sl::Result::eOk)
   {
      Warn(state, "slSetTagForFrame", uint32_t(result));
      state.idle_reason = "slSetTagForFrame failed";
      return false;
   }
   state.reset = !valid;
   if (valid)
      state.idle_reason = nullptr;
   return valid;
}
#endif

std::optional<PresentStatus> GetPresentStatus([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   sl::DLSSGState info;
   if (const sl::Result result = state.get_state(VIEWPORT, info, nullptr); result != sl::Result::eOk)
      Warn(state, "slDLSSGGetState", uint32_t(result));
   else
   {
      if (info.status != sl::DLSSGStatus::eOk && state.applied_enabled.value_or(false))
         Warn(state, "present status", uint32_t(info.status));
      return PresentStatus{info.numFramesActuallyPresented, uint32_t(info.status), info.inputsProcessingCompletionFence,
         info.lastPresentInputsProcessingCompletionFenceValue};
   }
#endif
   return std::nullopt;
}

void LogGenerating([[maybe_unused]] State& state, [[maybe_unused]] const std::optional<PresentStatus>& status, [[maybe_unused]] HWND window)
{
// Development builds only: it changes with focus and menus
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE && DEVELOPMENT
   std::string reason;
   if (state.idle_reason)
      reason = state.idle_reason;
   else if (!status)
      reason = "no DLSS-G state from Streamline";
   else if (status->frames <= 1 || status->status != 0)
   {
      // DLSS-G stops interpolating while the game's window isn't the foreground one ("DLSS-G disabled: window not focused" in
      // Streamline's log), with status still eOk: a one-frame present then isn't a fault. Check focus before debugging it.
      const bool focused = !window || GetForegroundWindow() == window;
      reason = std::format("Streamline presented {} frame(s), status 0x{:x}{}", status->frames, status->status, focused ? "" : " (the window isn't focused)");
   }
   if (reason == state.logged_idle_reason)
      return;
   if (reason.empty())
      Log::Verbose("FG DLSS-G: generating");
   else
      Log::Verbose("FG DLSS-G: not generating: {}", reason);
   state.logged_idle_reason = std::move(reason);
#endif
}
} // namespace DlssG
} // namespace FG
} // namespace Effects
} // namespace Luma
