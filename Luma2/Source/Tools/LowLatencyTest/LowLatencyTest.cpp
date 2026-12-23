// Core's low latency logic (Effects/LowLatency) without a GPU: FramePacer and FrameLimiter against a simulated CPU, GPU and clock, and
// ReflexSession's calls per frame against a fake driver.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "Effects/LowLatency/FramePacer.hpp"
#include "Effects/LowLatency/LowLatencyPolicy.hpp"
#include "Effects/LowLatency/ReflexSession.hpp"

using namespace Luma::Effects::LowLatency;

namespace {
int failures = 0;

void Check(bool passed, const char* what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what);
   failures += passed ? 0 : 1;
}

// ---- Pacer and limiter ----

struct Load
{
   double cpu_ms;
   double gpu_ms;
   double jitter; // Of both, as a fraction
   double limit_ms = 0.0;
};

struct Result
{
   double latency_ms; // Frame start to the GPU's end
   double frame_ms;
};

// The present returns once at most `QUEUE` frames wait for the GPU, as DXGI's frame latency does
Result Simulate(const Load& load, bool paced)
{
   constexpr int FRAMES = 3000;
   constexpr int WARM_UP = 500;
   constexpr int QUEUE = 2;
   FramePacer pacer;
   FrameLimiter limiter;
   std::vector<double> ends;
   uint32_t random = 1;
   const auto vary = [&](double value) {
      random = random * 1664525u + 1013904223u;
      return value * (1.0 + load.jitter * (double(random >> 16) / 32767.5 - 1.0));
   };
   double now_ms = 1000.0;
   double latency_ms = 0.0;
   double first_end_ms = 0.0;
   for (int i = 0; i < FRAMES; i++)
   {
      const double start_ms = now_ms;
      now_ms += vary(load.cpu_ms);
      const double present_ms = now_ms;
      ends.push_back(std::max(present_ms, i ? ends.back() : 0.0) + vary(load.gpu_ms));
      if (i >= QUEUE)
         now_ms = std::max(now_ms, ends[size_t(i - QUEUE)]);
      now_ms = std::max(now_ms, limiter.GetDeadlineMs(load.limit_ms, now_ms));
      if (paced && i > 1)
      {
         now_ms = std::max(now_ms, ends[size_t(i - 1)]);
         now_ms = std::max(now_ms, pacer.GetNextStartMs(start_ms, present_ms, ends[size_t(i - 1)]));
      }
      if (i == WARM_UP)
         first_end_ms = ends.back();
      if (i > WARM_UP)
         latency_ms += ends.back() - start_ms;
   }
   constexpr double COUNTED = FRAMES - WARM_UP - 1;
   return {latency_ms / COUNTED, (ends.back() - first_end_ms) / COUNTED};
}

void TestPacer()
{
   const Load gpu_bound = {.cpu_ms = 4.0, .gpu_ms = 10.0, .jitter = 0.05};
   const Result queued = Simulate(gpu_bound, false);
   const Result paced = Simulate(gpu_bound, true);
   std::printf("       GPU bound: %.2f ms latency at %.2f ms per frame, paced %.2f at %.2f\n", queued.latency_ms, queued.frame_ms, paced.latency_ms, paced.frame_ms);
   Check(queued.latency_ms > 25.0, "the simulated queue builds latency without the pacer");
   Check(paced.latency_ms < 17.0, "GPU bound: the pacer empties the queue");
   Check(paced.frame_ms < queued.frame_ms * 1.02, "GPU bound: at most 2 % of the frame rate for it");

   const Load cpu_bound = {.cpu_ms = 12.0, .gpu_ms = 5.0, .jitter = 0.05};
   Check(Simulate(cpu_bound, true).frame_ms < Simulate(cpu_bound, false).frame_ms * 1.01, "CPU bound: the pacer doesn't slow it down");

   Load limited = gpu_bound;
   limited.limit_ms = 15.0;
   const Result both = Simulate(limited, true);
   Check(std::abs(both.frame_ms - 15.0) < 0.05 && both.latency_ms < 17.0, "the limiter and the pacer together hold the limit and the latency");

   FramePacer pacer;
   pacer.GetNextStartMs(0.0, 5.0, 4.0);
   Check(pacer.GetNextStartMs(10.0, 500.0, 480.0) == 0.0, "a loading frame isn't paced");
}

void TestLimiter()
{
   FrameLimiter limiter;
   Check(limiter.GetDeadlineMs(10.0, 100.0) == 100.0, "the first frame doesn't wait");
   Check(limiter.GetDeadlineMs(10.0, 103.0) == 110.0, "a fast frame waits for the interval");
   Check(limiter.GetDeadlineMs(10.0, 114.0) == 120.0, "a short delay is made up for by the next wait");
   Check(limiter.GetDeadlineMs(10.0, 200.0) == 200.0 && limiter.GetDeadlineMs(10.0, 201.0) == 210.0, "a late frame doesn't get its time back");
   Check(limiter.GetDeadlineMs(0.0, 215.0) == 0.0, "no limit, no wait");
   Check(std::abs(GetVrrFpsLimit(120.f) - 116.f) < 0.01f && GetVrrFpsLimit(0.f) == 0.f, "the limit is just below the refresh rate, none if unknown");
}

// ---- Reflex ----

class FakeDriver final : public ReflexBackend
{
public:
   bool supported = true;
   bool smooth_motion = false;
   bool game_sleeps = false; // Seen by the status
   bool sees_own_sleep = true;
   bool ignores_mode = false; // A tool keeps it off
   uint32_t other_sleeps = 0;
   bool ping = false;
   Mode mode = Mode::Off;
   int sleeps = 0;
   int stats = 0;
   std::vector<ReflexFrameReport> reports;
   std::string calls;

   std::optional<ReflexSleepStatus> GetSleepStatus() override
   {
      if (!supported)
         return std::nullopt;
      return ReflexSleepStatus{.low_latency = mode != Mode::Off && !ignores_mode, .game_sleep = game_sleeps || (sees_own_sleep && sleeps > 0)};
   }

   bool SetMode(Mode new_mode) override
   {
      calls += "mode" + std::to_string(int(new_mode)) + " ";
      mode = new_mode;
      return supported;
   }

   void Sleep() override
   {
      calls += "sleep ";
      sleeps++;
   }

   void Mark(ReflexMarker marker, uint64_t frame_id) override
   {
      constexpr const char* NAMES[] = {"sim+", "sim-", "submit+", "submit-", "present+", "present-", "ping"};
      calls += NAMES[size_t(marker)] + std::to_string(frame_id - ReflexSession::FIRST_FRAME_ID) + " ";
   }

   std::vector<ReflexFrameReport> GetReports() override { return reports; }

   bool HasSmoothMotion() override { return smooth_motion; }

   bool WatchOtherSleeps() override { return true; }

   uint32_t GetOtherSleeps() override { return other_sleeps; }

   void StartStats() override { stats++; }

   void StopStats() override { stats--; }

   bool TakePing() override { return std::exchange(ping, false); }
};

struct Reflex
{
   FakeDriver driver;
   ReflexSession session;

   explicit Reflex(bool marks_when_off = false) : session(driver, marks_when_off) {}

   std::string Present(Mode mode = Mode::On)
   {
      driver.calls.clear();
      session.BeginPresent();
      driver.calls += "| ";
      session.FinishPresent(mode);
      return driver.calls;
   }

   void Present(int count, Mode mode = Mode::On)
   {
      for (int i = 0; i < count; i++)
         Present(mode);
   }

   void Detect() { Present(int(ReflexSession::DETECTION_PRESENTS)); }
};

void TestReflexOrder()
{
   Reflex reflex;
   reflex.Detect();
   Check(reflex.driver.sleeps == 0 && reflex.driver.calls == "| ", "the driver isn't touched while watching for the game's Reflex");
   Check(reflex.Present() == "| mode1 sleep sim+1 submit+1 ", "first frame: the mode, the sleep, then the next frame's start");
   Check(reflex.Present() == "sim-1 submit-1 present+1 | present-1 sleep sim+2 submit+2 ", "the markers and one sleep per frame, in order");
   reflex.driver.ping = true;
   Check(reflex.Present() == "ping2 sim-2 submit-2 present+2 | present-2 sleep sim+3 submit+3 ", "the latency ping is marked before the simulation's end");
   Check(reflex.Present(Mode::OnBoost).find("mode2 present-3 sleep") != std::string::npos, "a new mode is applied before the sleep");
   const int before = reflex.driver.sleeps;
   reflex.Present(1000);
   Check(reflex.driver.sleeps == before + 1000 && reflex.session.GetState() == ReflexState::Running, "1000 frames, 1000 sleeps");
   Check(reflex.Present(Mode::Off) == "sim-1004 submit-1004 present+1004 | mode0 present-1004 " && reflex.session.GetState() == ReflexState::Inactive,
      "off: the frame ends without a sleep or new markers");
   Check(reflex.Present(Mode::Off) == "| " && reflex.driver.stats == 0, "off: nothing, and the stats stopped");
   Check(reflex.Present() == "| mode1 sleep sim+1005 submit+1005 ", "on again");

   Reflex marking(true);
   marking.Detect();
   marking.Present(Mode::Off);
   Check(marking.Present(Mode::Off) == "sim-1 submit-1 present+1 | present-1 sim+2 submit+2 ", "Development: marked without a sleep while off");
}

void TestReflexOwners()
{
   const auto stays_out = [](Reflex& reflex, ReflexState state) {
      const int sleeps = reflex.driver.sleeps;
      reflex.Present(300);
      return reflex.session.GetState() == state && reflex.driver.sleeps == sleeps && reflex.driver.calls == "| " && reflex.driver.stats == 0;
   };
   Reflex status;
   status.driver.game_sleeps = true;
   Check(stays_out(status, ReflexState::Other) && status.driver.sleeps == 0, "a game that sleeps from the start: never a sleep of Luma's");

   Reflex detecting;
   detecting.Present(20);
   detecting.driver.other_sleeps++;
   Check(stays_out(detecting, ReflexState::Other) && detecting.driver.sleeps == 0, "a game's first sleep while watching: never a sleep of Luma's");

   Reflex late;
   late.Detect();
   late.Present(50);
   const int before = late.driver.sleeps;
   late.driver.other_sleeps++;
   late.Present(1);
   Check(late.driver.sleeps == before && stays_out(late, ReflexState::Other), "a game that starts later: Luma stops in the same frame");

   Reflex markers;
   markers.Detect();
   markers.Present(5);
   markers.driver.reports = {{.frame_id = 1234}};
   markers.Present(int(ReflexSession::CHECK_INTERVAL));
   Check(stays_out(markers, ReflexState::Other), "another owner's markers: Luma stops");

   Reflex unsupported;
   unsupported.driver.supported = false;
   Check(stays_out(unsupported, ReflexState::Unsupported) && unsupported.driver.sleeps == 0, "no Reflex here: unsupported");

   Reflex smooth_motion;
   smooth_motion.driver.smooth_motion = true;
   Check(stays_out(smooth_motion, ReflexState::SmoothMotion), "Smooth Motion: left to the driver");

   Reflex overridden;
   overridden.Detect();
   overridden.driver.ignores_mode = true;
   overridden.Present(int(ReflexSession::DETECTION_PRESENTS + ReflexSession::OWNER_PRESENTS) + 1);
   const bool found = overridden.session.IsOverridden() && overridden.session.GetState() == ReflexState::Running;
   overridden.driver.ignores_mode = false;
   overridden.Present(int(ReflexSession::CHECK_INTERVAL));
   Check(found && !overridden.session.IsOverridden(), "a tool that keeps the mode off is found, and its end too");

   Reflex swallowed;
   swallowed.driver.sees_own_sleep = false;
   swallowed.Detect();
   swallowed.Present(int(ReflexSession::DETECTION_PRESENTS + ReflexSession::OWNER_PRESENTS) + 1);
   Check(stays_out(swallowed, ReflexState::Other), "a tool that takes Luma's sleeps owns it");
}

void TestFrameGeneration()
{
   Reflex reflex;
   reflex.Detect();
   reflex.Present(10);
   reflex.session.Pause();
   Check(reflex.driver.stats == 0, "frame generation takes over: the stats stop");
   // Its own sleeps and markers
   reflex.driver.other_sleeps += 500;
   reflex.driver.reports = {{.frame_id = 900}};
   reflex.session.Restart();
   Check(reflex.Present() == "| mode1 sleep sim+11 submit+11 ", "after frame generation: its sleeps and markers aren't another owner");
   reflex.Present(100);
   Check(reflex.session.GetState() == ReflexState::Running, "and Luma keeps running");
   reflex.driver.reports = {{.frame_id = 901}};
   reflex.Present(int(ReflexSession::CHECK_INTERVAL));
   Check(reflex.session.GetState() == ReflexState::Other, "but newer markers are");
}

void TestPolicy()
{
   bool one_sleep = true;
   bool stands_down = true;
   for (int bits = 0; bits < 32; bits++)
      for (int reflex = 0; reflex <= int(ReflexState::SmoothMotion); reflex++)
         for (int mode = 0; mode < int(Mode::Count); mode++)
         {
            const PresentConditions conditions = {
               .fg_owns_latency = (bits & 1) != 0,
               .native_fg = (bits & 2) != 0,
               .via_d3d12_proxy = (bits & 4) != 0,
               .xell_on_nvidia = (bits & 8) != 0,
               .force_pacer = (bits & 16) != 0,
            };
            const ReflexState state = ReflexState(reflex);
            const Plan plan = GetPlan(conditions, state, Mode(mode));
            // The forced pacer runs the session with its mode off
            const bool reflex_sleeps = plan.runs_reflex && !IsFinal(state) && !conditions.force_pacer && mode != 0;
            one_sleep &= !(reflex_sleeps && plan.paces);
            const bool owned = conditions.fg_owns_latency || conditions.native_fg;
            const bool other = !conditions.via_d3d12_proxy && (state == ReflexState::Other || state == ReflexState::SmoothMotion);
            stands_down &= !((owned || other || mode == 0) && (reflex_sleeps || plan.paces));
         }
   Check(one_sleep, "never the pacer and Reflex in one frame");
   Check(stands_down, "neither with the mode off, another owner, or frame generation that has its own");
   Check(GetPlan({}, ReflexState::Unsupported, Mode::On).paces, "no Reflex: the pacer");
   Check(GetPlan({.via_d3d12_proxy = true}, ReflexState::Running, Mode::On).paces && !GetPlan({.via_d3d12_proxy = true}, ReflexState::Running, Mode::On).runs_reflex,
      "D3D11 through D3D12: the pacer on every GPU");
}
} // namespace

int main()
{
   TestPacer();
   TestLimiter();
   TestReflexOrder();
   TestReflexOwners();
   TestFrameGeneration();
   TestPolicy();
   std::printf("%d failed\n", failures);
   return failures;
}
