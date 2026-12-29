#include "Effects/LowLatency/ReflexSession.hpp"

#include <algorithm>
#include <utility>

namespace Luma {
namespace Effects {
namespace LowLatency {
ReflexSession::ReflexSession(ReflexBackend& backend, bool marks_when_off) : backend(backend), marks_when_off(marks_when_off)
{
}

ReflexSession::~ReflexSession()
{
   StopStats();
}

void ReflexSession::StopStats()
{
   if (std::exchange(has_stats, false))
      backend.StopStats();
}

void ReflexSession::SetOther(const char* reason)
{
   state = ReflexState::Other;
   other_reason = reason;
}

bool ReflexSession::HasOtherFrames()
{
   return std::ranges::any_of(backend.GetReports(), [this](const ReflexFrameReport& report) {
      return report.frame_id > started_frame_id || (report.frame_id > known_frame_id && report.frame_id < FIRST_FRAME_ID);
   });
}

void ReflexSession::BeginPresent(std::optional<uint64_t> game_frame)
{
   if (game_frame)
   {
      has_markers = *game_frame != 0;
      frame_id = (has_markers ? *game_frame : frame_id);
   }
   marks_submit = game_frame.has_value();
   if (!has_markers)
      return;
   // The ping arrived during this frame's simulation (the game's message loop)
   if (backend.TakePing())
      backend.Mark(ReflexMarker::LatencyPing, frame_id);
   backend.Mark(ReflexMarker::SimulationEnd, frame_id);
   if (marks_submit)
      backend.Mark(ReflexMarker::RenderSubmitStart, frame_id);
   backend.Mark(ReflexMarker::RenderSubmitEnd, frame_id);
   backend.Mark(ReflexMarker::PresentStart, frame_id);
}

void ReflexSession::Detect()
{
   const std::optional<ReflexSleepStatus> status = backend.GetSleepStatus();
   if (!status)
      state = ReflexState::Unsupported;
   else if (backend.HasSmoothMotion())
      state = ReflexState::SmoothMotion;
   // Not the low latency mode alone: the control panel's can set it (the game's own sleep can't)
   else if (status->game_sleep)
      SetOther("sleep status at start");
   else if (presents == 0)
   {
      other_sleeps_seen = backend.GetOtherSleeps();
      watches_sleeps = backend.WatchOtherSleeps();
   }
   presents++;
}

// Another owner of the sleep mode without markers of its own, or started later: while Luma's is on, the driver's stays off or never sees
// Luma's sleep (Display Commander takes Luma's calls for the game's and applies its own mode). It ends by itself once the tool passes
// Luma's mode on again. The driver's on while Luma's is off isn't one: the control panel's "Low Latency Mode" does that too.
bool ReflexSession::CheckOwner()
{
   if (++mode_presents < DETECTION_PRESENTS || mode_presents % CHECK_INTERVAL != 0)
      return true;
   const std::optional<ReflexSleepStatus> status = backend.GetSleepStatus();
   // Also when the mode just came back on, as the driver sees the sleep later than the mode
   if (!status || (status->low_latency && (status->game_sleep || overridden)))
   {
      mode_presents = DETECTION_PRESENTS;
      overridden = false;
      return true;
   }
   if (mode_presents < DETECTION_PRESENTS + OWNER_PRESENTS)
      return true;
   if (status->low_latency)
   {
      SetOther("the driver sees no sleep with Luma's mode on");
      return false;
   }
   overridden = true;
   return true;
}

bool ReflexSession::ApplyMode(Mode mode)
{
   if (applied_mode == mode)
      return mode == Mode::Off || CheckOwner();
   if (!backend.SetMode(mode))
   {
      state = ReflexState::Unsupported;
      return false;
   }
   applied_mode = mode;
   mode_presents = 0;
   overridden = false;
   return true;
}

// Whether the next frame sleeps or has markers
bool ReflexSession::CheckFrame(Mode mode)
{
   // Every return but the last leaves the next frame unmarked. The stats run while Luma marks the frames, so they stop a present after the
   // state became final, off or detecting.
   const bool had_markers = std::exchange(has_markers, false);
   if (!had_markers)
      StopStats();
   if (IsFinal(state))
      return false;
   if (watches_sleeps && backend.GetOtherSleeps() != other_sleeps_seen)
   {
      SetOther("another sleep call");
      return false;
   }
   if (presents < DETECTION_PRESENTS)
   {
      Detect();
      return false;
   }
   // Another Reflex (the game's or a tool's) started later: leave it to that, and its sleep mode
   const bool turning_on = applied_mode == Mode::Off && mode != Mode::Off;
   if (((had_markers && frame_id % CHECK_INTERVAL == 0) || turning_on) && HasOtherFrames())
   {
      SetOther("another owner's markers");
      return false;
   }
   if (!ApplyMode(mode))
      return false;
   if (had_markers)
      backend.Mark(ReflexMarker::PresentEnd, frame_id);
   state = mode == Mode::Off ? ReflexState::Inactive : ReflexState::Running;
   if (mode == Mode::Off && !marks_when_off)
      return false;
   // Before the frame's first markers, so a trace has all of them
   if (!std::exchange(has_stats, true))
      backend.StartStats();
   return true;
}

bool ReflexSession::EndFrame(Mode mode)
{
   const bool starts_next = CheckFrame(mode);
   next_mode = starts_next ? std::optional(mode) : std::nullopt;
   return starts_next;
}

uint64_t ReflexSession::StartGameFrame()
{
   const std::optional<Mode> mode = next_mode;
   if (!mode)
      return 0;
   if (*mode != Mode::Off)
      backend.Sleep();
   const uint64_t started = ++started_frame_id;
   backend.Mark(ReflexMarker::SimulationStart, started);
   return started;
}

void ReflexSession::FinishPresent(Mode mode)
{
   if (!EndFrame(mode))
      return;
   frame_id = StartGameFrame();
   has_markers = true;
   backend.Mark(ReflexMarker::RenderSubmitStart, frame_id);
}

void ReflexSession::Pause()
{
   next_mode = std::nullopt;
   has_markers = false;
   StopStats();
}

void ReflexSession::Restart()
{
   Pause();
   if (IsFinal(state))
      return;
   if (!watches_sleeps)
      watches_sleeps = backend.WatchOtherSleeps();
   other_sleeps_seen = backend.GetOtherSleeps();
   presents = DETECTION_PRESENTS; // The driver's status still shows frame generation's sleeps
   for (const ReflexFrameReport& report : backend.GetReports())
      if (report.frame_id < FIRST_FRAME_ID)
         known_frame_id = std::max(known_frame_id, report.frame_id);
   state = ReflexState::Inactive;
   applied_mode = Mode::Off;
   mode_presents = 0;
   overridden = false;
}

void ReflexSession::Retarget()
{
   if (state == ReflexState::Unsupported)
   {
      // Another owner hasn't been looked for yet
      state = ReflexState::Inactive;
      applied_mode = Mode::Off;
      presents = 0;
   }
   else
      Restart();
   if (!IsFinal(state) && !backend.GetSleepStatus())
      state = ReflexState::Unsupported;
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
