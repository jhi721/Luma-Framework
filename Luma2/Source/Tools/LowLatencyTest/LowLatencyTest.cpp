// Core's low latency logic (Effects/LowLatency) without a GPU: FramePacer and FrameLimiter against a simulated CPU, GPU and clock, and
// ReflexSession's calls per frame against a fake driver. GameFrames, with the calls and presents of a game whose frames are known.

#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "Effects/LowLatency/FramePacer.hpp"
#include "Effects/LowLatency/GameFrames.hpp"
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

// A main thread that simulates a frame while another one draws and presents the last, which returns once at most one frame waits for the GPU
Result SimulateTwoThreads(double main_ms, double draw_ms, double gpu_ms, double jitter, bool paced)
{
   constexpr int FRAMES = 3000;
   constexpr int WARM_UP = 500;
   FramePacer pacer;
   std::vector<double> starts, presents, ends;
   uint32_t random = 1;
   const auto vary = [&](double value) {
      random = random * 1664525u + 1013904223u;
      return value * (1.0 + jitter * (double(random >> 16) / 32767.5 - 1.0));
   };
   double main_free_ms = 1000.0, draw_free_ms = 1000.0, latency_ms = 0.0;
   size_t measured = 0;
   for (int i = 0; i < FRAMES; i++)
   {
      double start_ms = main_free_ms;
      if (paced)
      {
         for (; measured < ends.size() && ends[measured] <= main_free_ms; measured++)
            pacer.AddFrame(starts[measured], presents[measured], ends[measured]);
         start_ms = std::max(start_ms, pacer.GetQueuedStartMs(uint32_t(ends.size() - measured)));
      }
      const double kick_ms = std::max(start_ms + vary(main_ms), draw_free_ms);
      const double present_ms = kick_ms + vary(draw_ms);
      starts.push_back(start_ms);
      presents.push_back(present_ms);
      ends.push_back(std::max(present_ms, i ? ends.back() : 0.0) + vary(gpu_ms));
      main_free_ms = kick_ms;
      draw_free_ms = std::max(present_ms, i ? ends[size_t(i - 1)] : 0.0);
      if (i > WARM_UP)
         latency_ms += ends.back() - start_ms;
   }
   constexpr double COUNTED = FRAMES - WARM_UP - 1;
   return {latency_ms / COUNTED, (ends.back() - ends[WARM_UP]) / COUNTED};
}

// The same with a generator that works beside the game on the GPU, and whose present returns `pace_ms` after its last frame is done
Result SimulateGenerator(double main_ms, double draw_ms, double gpu_ms, double jitter, double pace_ms, bool paced, double limit_ms = 0.0, double later_gpu_ms = 0.0)
{
   constexpr int FRAMES = 5000, WARM_UP = 1500, CHANGE = 1000;
   constexpr double GENERATOR_MS = 4.0, TAIL_MS = 0.4; // The main thread's own work after it waited
   FramePacer pacer;
   StartDelay delay;
   std::vector<double> starts, presents, ends, returns;
   uint32_t random = 1;
   const auto vary = [&](double value) {
      random = random * 1664525u + 1013904223u;
      return value * (1.0 + jitter * (double(random >> 16) / 32767.5 - 1.0));
   };
   double ready_ms = 1000.0, generated_ms = 0.0, next_ms = 0.0, latency_ms = 0.0;
   size_t measured = 0;
   for (int i = 0; i < FRAMES; i++)
   {
      if (i == CHANGE && later_gpu_ms > 0.0)
         gpu_ms = later_gpu_ms;
      double start_ms = ready_ms;
      if (limit_ms > 0.0)
         start_ms = next_ms = std::max(next_ms + limit_ms, start_ms);
      if (paced)
      {
         for (; measured < ends.size() && ends[measured] <= start_ms; measured++)
            pacer.AddFrame(starts[measured], presents[measured], ends[measured]);
         start_ms = std::max(start_ms, pacer.GetQueuedStartMs(uint32_t(ends.size() - measured)));
         if (i > 1)
            start_ms = std::max(start_ms, ready_ms + delay.GetDelayMs(ready_ms, returns.back() <= ready_ms ? returns.back() : returns[size_t(i - 2)]));
      }
      const double kick_ms = std::max(start_ms + vary(main_ms), i ? returns.back() : 0.0);
      const double present_ms = kick_ms + vary(draw_ms);
      starts.push_back(start_ms);
      presents.push_back(present_ms);
      ends.push_back(std::max(present_ms, i ? ends.back() : 0.0) + vary(gpu_ms));
      returns.push_back(std::max(present_ms, i ? generated_ms + pace_ms : 0.0));
      generated_ms = std::max(ends.back(), generated_ms) + vary(GENERATOR_MS);
      ready_ms = kick_ms + vary(TAIL_MS);
      if (i > WARM_UP)
         latency_ms += ends.back() - start_ms;
   }
   constexpr double COUNTED = FRAMES - WARM_UP - 1;
   return {latency_ms / COUNTED, (ends.back() - ends[WARM_UP]) / COUNTED};
}

void TestStartDelay()
{
   const auto run = [](auto... load) { return std::pair(SimulateGenerator(load..., false), SimulateGenerator(load..., true)); };
   const auto [queued, paced] = run(2.0, 4.0, 8.0, 0.05, 6.0);
   std::printf("       a present that waits for the generator: %.2f ms latency at %.2f ms per frame, paced %.2f at %.2f\n", queued.latency_ms, queued.frame_ms, paced.latency_ms, paced.frame_ms);
   Check(paced.latency_ms < queued.latency_ms - 6.0, "generator: the game no longer waits for the present");
   Check(paced.frame_ms < queued.frame_ms * 1.01, "generator: at most 1 % of the frame rate for it");
   const auto [uneven, uneven_paced] = run(2.0, 4.0, 8.0, 0.3, 6.0);
   Check(uneven_paced.latency_ms < uneven.latency_ms - 2.0 && uneven_paced.frame_ms < uneven.frame_ms * 1.01, "generator: with uneven frames too");
   const auto [bound, bound_paced] = run(5.0, 12.0, 4.0, 0.1, 2.0);
   Check(bound_paced.latency_ms < bound.latency_ms - 3.0 && bound_paced.frame_ms < bound.frame_ms * 1.01, "generator, CPU bound: the same");
   const Result main_bound = SimulateGenerator(14.0, 3.0, 3.0, 0.05, 1.0, false), main_paced = SimulateGenerator(14.0, 3.0, 3.0, 0.05, 1.0, true);
   Check(main_paced.frame_ms < main_bound.frame_ms * 1.01, "generator, bound by the game's thread: it isn't slowed down");
   for (const double later_ms : {4.0, 14.0})
   {
      const Result before = SimulateGenerator(2.0, 4.0, 8.0, 0.05, 6.0, false, 0.0, later_ms), after = SimulateGenerator(2.0, 4.0, 8.0, 0.05, 6.0, true, 0.0, later_ms);
      Check(after.latency_ms < before.latency_ms - 5.0 && after.frame_ms < before.frame_ms * 1.01, later_ms < 8.0 ? "generator: after the load fell" : "generator: after the load rose");
   }
   const Result limited = SimulateGenerator(2.0, 4.0, 8.0, 0.05, 6.0, true, 20.0);
   Check(std::abs(limited.frame_ms - 20.0) < 0.05 && limited.latency_ms < 15.0, "generator: a limit is held, with its latency");
   StartDelay loading;
   for (int i = 0; i < 100; i++)
      loading.GetDelayMs(1000.0 + i * 10.0, 999.5 + i * 10.0);
   Check(loading.GetDelayMs(2000.0, 1999.5) > 3.0 && loading.GetDelayMs(2500.0, 2499.5) == 0.0, "generator: loading starts it over");
}

void TestPacerAtGameStart()
{
   const Result queued = SimulateTwoThreads(2.0, 4.0, 8.0, 0.05, false), paced = SimulateTwoThreads(2.0, 4.0, 8.0, 0.05, true);
   std::printf("       two threads, GPU bound: %.2f ms latency at %.2f ms per frame, paced at the input %.2f at %.2f\n", queued.latency_ms, queued.frame_ms, paced.latency_ms, paced.frame_ms);
   Check(paced.latency_ms < queued.latency_ms - 5.0 && paced.latency_ms < 17.0, "game start, GPU bound: the pacer empties the queue");
   Check(paced.frame_ms < queued.frame_ms * 1.02, "game start, GPU bound: at most 2 % of the frame rate for it");
   Check(SimulateTwoThreads(3.0, 7.0, 3.0, 0.05, true).frame_ms < SimulateTwoThreads(3.0, 7.0, 3.0, 0.05, false).frame_ms * 1.01, "game start, CPU bound: the pacer doesn't slow it down");
}

// ---- The game's frames ----

// Its calls and presents on two threads, by turns. `frame` is the game's own number of each.
struct GameThreads
{
   const int device = 0;
   GameFrames frames;
   double now_ms = 1000.0;
   std::map<uint64_t, int> known; // The game's by GameFrames'
   int last_unknown = -1;
   int calls_waited = 0;

   // Whether it waited
   bool Call(int frame, double at_ms = 0.0)
   {
      now_ms = std::max(now_ms, at_ms);
      const std::optional<GameFrames::Start> start = frames.BeginStart(now_ms);
      if (start)
      {
         known[start->number] = frame;
         frames.EndStart({.number = start->number, .reflex_id = uint64_t(frame), .start_ms = now_ms});
         calls_waited++;
      }
      return start.has_value();
   }

   struct Shown
   {
      int frame = 0; // The game's, by its call. 0 when unknown or started by a present.
      bool waited = false;
   };

   // On its own thread, as the game's
   Shown Present(double at_ms = 0.0)
   {
      now_ms = std::max(now_ms, at_ms);
      Shown shown;
      std::thread([&] {
         if (!frames.BeginPresent(&device, now_ms))
            return;
         const GameFrames::Present present = *frames.FindPresent(&device);
         if (present.frame && known.contains(present.frame->number))
            shown.frame = known[present.frame->number];
         shown.waited = present.waits;
         frames.EndPresent(&device, now_ms);
      }).join();
      return shown;
   }

   void Start()
   {
      Call(-1);
      Present();
      Call(-1);
      Present();
   }
};

void TestGameFrames()
{
   {
      GameThreads game;
      Check(!game.frames.IsUsed() && !game.frames.BeginPresent(&game.device, 1.0) && !game.frames.FindPresent(&game.device), "frames: nothing in a game that doesn't call");
      Check(!game.Call(1) && game.Present().waited, "frames: the first present after the first call still waits");
      Check(!game.Call(2), "frames: so the call after it doesn't");
      Check(!game.Present().waited && game.Call(3), "frames: then the calls wait, and the presents don't");
      const GameThreads::Shown before = game.Present();
      game.Call(4);
      const bool ahead = game.Call(5);
      const GameThreads::Shown after = game.Present(), last = game.Present();
      Check(before.frame == 3 && ahead && after.frame == 4 && last.frame == 5, "frames: a call before the last frame's present is the next frame's");
      Check(!before.waited && !after.waited && !last.waited, "frames: one wait per frame");
   }
   {
      GameThreads game;
      game.Start();
      game.Call(1);
      game.Present();
      const std::optional<GameFrames::Start> start = game.frames.BeginStart(game.now_ms);
      const GameThreads::Shown during = game.Present();
      game.frames.EndStart({.number = start->number, .start_ms = game.now_ms});
      Check(!during.waited && during.frame == 0, "frames: a present during the call's wait doesn't wait too");
      Check(!game.Present().waited, "frames: and leaves the call its frame");
   }
   {
      GameThreads game;
      game.Start();
      game.Call(1);
      game.Present();
      bool waited = true;
      for (int i = 0; i < 5; i++)
         waited &= game.Present().waited;
      Check(waited, "frames: every present without a call waits (a video, a loading screen)");
      const bool call = game.Call(2);
      const GameThreads::Shown shown = game.Present();
      Check(!call && !shown.waited && game.Call(3) && game.Present().frame == 3, "frames: the next call takes over, without a second wait");

      std::optional<GameFrames::Start> start;
      game.Present();
      std::thread([&] {
         game.frames.BeginPresent(&game.device, game.now_ms);
         std::thread([&] { start = game.frames.BeginStart(game.now_ms); }).join(); // Its frame
         std::thread([&] { start = start ? start : game.frames.BeginStart(game.now_ms); }).join(); // One too many
         game.frames.EndPresent(&game.device, game.now_ms);
      }).join();
      Check(!start, "frames: no call waits during a present's wait");
   }

   // The game gives a frame up now and then. Its frames take 10 ms, one starts every 12: each call comes after the last present.
   {
      GameThreads game;
      game.Start();
      double at_ms = game.now_ms;
      int wrong = 0, wrong_late = 0;
      for (int frame = 1; frame <= 400; frame++)
      {
         at_ms += 12.0;
         game.Call(frame, at_ms);
         if (frame % 50 == 0)
            continue;
         const bool is_wrong = game.Present(at_ms + 10.0).frame != frame;
         wrong += is_wrong;
         wrong_late += is_wrong && frame % 50 > 8 && frame > 2;
      }
      Check(wrong_late == 0 && wrong < 70, "frames: a frame that is given up shifts the next ones for a few presents only");
   }
   // They take 16 ms: each call comes before the last frame's present
   {
      GameThreads game;
      game.Start();
      double at_ms = game.now_ms;
      int wrong_late = 0;
      for (int frame = 1; frame <= 400; frame++)
      {
         at_ms += 12.0;
         game.Call(frame, at_ms);
         const bool last_given_up = (frame - 1) % 50 == 0;
         if (frame > 1 && !last_given_up)
            wrong_late += game.Present(at_ms + 4.0).frame != frame - 1 && (frame - 1) % 50 > 3 && frame > 4;
      }
      Check(wrong_late == 0, "frames: nor when the game is a frame ahead");
   }
   // From the one to the other and back, with none given up
   {
      GameThreads game;
      game.Start();
      double at_ms = game.now_ms;
      int wrong = 0;
      bool pending = false;
      for (int frame = 1; frame <= 400; frame++)
      {
         at_ms += 12.0;
         game.Call(frame, at_ms);
         if (pending)
            wrong += game.Present(at_ms + 1.0).frame != frame - 1 && frame > 3;
         pending = frame / 40 % 2 == 1;
         if (!pending)
            wrong += game.Present(at_ms + 10.5).frame != frame && frame > 3;
      }
      Check(wrong == 0, "frames: a game that gets a frame ahead, and falls back, keeps its pairs");
   }
   {
      GameThreads game;
      game.Start();
      game.Call(1);
      game.Present();
      const int waited = game.calls_waited;
      for (int i = 2; i < 50; i++)
         game.Call(i);
      Check(game.calls_waited == waited + 2, "frames: from the third call without a present on, none waits");
      game.Call(50);
      game.Present();
      Check(game.Call(51), "frames: until the game presents");
   }
   {
      GameThreads game;
      game.Start();
      game.Call(1);
      game.Present();
      const int other = 0;
      Check(!game.frames.BeginPresent(&other, game.now_ms) && game.frames.BeginPresent(&other, game.now_ms + 2000.0), "frames: another device's presents count once the first one's stopped");
   }
   {
      // A job system can run the presenting job on the thread that waits for it: the game's
      GameFrames frames;
      const int device = 0;
      std::vector<uint64_t> started, shown;
      double now_ms = 1.0;
      const auto call = [&] {
         if (const auto start = frames.BeginStart(++now_ms))
         {
            started.push_back(start->number);
            frames.EndStart({.number = start->number, .start_ms = now_ms});
         }
      };
      const auto present = [&] {
         frames.BeginPresent(&device, ++now_ms);
         if (const auto found = frames.FindPresent(&device); found->frame && !found->frame->started_by_present)
            shown.push_back(found->frame->number);
         frames.EndPresent(&device, now_ms);
      };
      call();
      present();
      call();
      present();
      call();
      for (int i = 0; i < 20; i++)
      {
         call();
         present();
      }
      Check(shown.size() == 20 && std::ranges::equal(shown, std::span(started).first(20)), "frames: a present on the game's own thread after the next frame's call keeps its pair");
   }
}

void TestGameFramesLifetime()
{
   using namespace std::chrono_literals;
   GameThreads game;
   game.Start();
   game.Call(1);
   game.Present();
   for (const bool forgets : {false, true})
   {
      const std::optional<GameFrames::Start> start = game.frames.BeginStart(game.now_ms);
      std::atomic<bool> gone = false;
      std::thread other([&] {
         if (forgets)
            game.frames.Forget(&game.device);
         else
            const GameFrames::Hold hold(game.frames, &game.device);
         gone = true;
      });
      std::this_thread::sleep_for(20ms);
      const bool waited = !gone;
      game.frames.EndStart({.number = start->number, .start_ms = game.now_ms});
      other.join();
      Check(start && waited && gone, forgets ? "frames: a device goes after the game's wait" : "frames: and so does a swapchain");
      game.Present();
   }
   {
      const GameFrames::Hold hold(game.frames, &game.device);
      Check(!game.frames.BeginStart(game.now_ms), "frames: no call waits meanwhile");
   }
   game.frames.Forget(&game.device);
   Check(!game.frames.BeginStart(game.now_ms), "frames: nor without a device");

   // Both threads at full speed, with a swapchain that is made again now and then
   GameFrames frames;
   const int device = 0;
   std::atomic<int> waiting = 0, both = 0, calls = 0, presents = 0;
   std::atomic<bool> ended = false;
   std::atomic<bool> is_gone = false, used_gone = false;
   const auto wait = [&] {
      both += waiting++ != 0;
      used_gone = used_gone || is_gone;
      std::this_thread::yield();
      waiting--;
   };
   std::thread main_thread([&] {
      while (!ended)
      {
         if (const auto start = frames.BeginStart(1.0))
         {
            wait();
            calls++;
            frames.EndStart({.number = start->number, .start_ms = 1.0});
         }
         std::this_thread::yield();
      }
   });
   for (int i = 0; i < 100000; i++)
   {
      if (i % 100 == 0)
      {
         frames.Forget(&device);
         is_gone = true;
         std::this_thread::yield();
         is_gone = false;
      }
      if (!frames.BeginPresent(&device, 1.0))
         continue;
      if (frames.FindPresent(&device)->waits)
      {
         wait();
         presents++;
      }
      frames.EndPresent(&device, 1.0);
   }
   ended = true;
   main_thread.join();
   std::printf("       %d waits of calls and %d of presents\n", calls.load(), presents.load());
   Check(both == 0 && !used_gone && calls != 0 && presents != 0, "frames: two threads never wait at once, nor for what is gone");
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

// The game's call starts the frames, on another thread than the presents
void TestReflexAtGameStart()
{
   Reflex reflex;
   reflex.Detect();
   reflex.Present();
   std::string& calls = reflex.driver.calls;
   calls.clear();
   reflex.session.BeginPresent();
   reflex.session.EndFrame(Mode::On);
   Check(calls == "sim-1 submit-1 present+1 present-1 ", "game start: the present doesn't sleep");
   calls.clear();
   const uint64_t second = reflex.session.StartGameFrame();
   Check(calls == "sleep sim+2 ", "game start: the call does, and starts the simulation");
   const uint64_t third = reflex.session.StartGameFrame(); // Before the second one's present
   calls.clear();
   reflex.session.BeginPresent(second);
   reflex.session.EndFrame(Mode::On);
   Check(calls == "sim-2 submit+2 submit-2 present+2 present-2 ", "game start: the present ends its own frame, not the last started");
   calls.clear();
   reflex.session.BeginPresent(third);
   reflex.session.FinishPresent(Mode::On);
   Check(calls == "sim-3 submit+3 submit-3 present+3 present-3 sleep sim+4 submit+4 ", "game start: without a call the present sleeps again");
   calls.clear();
   reflex.session.BeginPresent(0);
   Check(calls.empty(), "game start: a frame without markers gets none at its present");
   reflex.session.EndFrame(Mode::On);
   reflex.session.Pause();
   calls.clear();
   Check(reflex.session.StartGameFrame() == 0 && calls.empty(), "game start: nothing while frame generation has its own");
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
   Check(!GetPlan({.via_d3d12_proxy = true, .xell_on_nvidia = true}, ReflexState::Running, Mode::On).paces && GetPlan({.via_d3d12_proxy = true, .xell_on_nvidia = true, .force_pacer = true}, ReflexState::Running, Mode::On).paces,
      "XeSS-FG on NVIDIA after the present: XeLL alone, unless the pacer is forced");
}

void TestMedian()
{
   std::vector<double> none, one = {5.0}, reports = {14.0, 60000.0, 13.0, 15.0, 3.0};
   Check(GetMedian(none) == 0.0 && GetMedian(one) == 5.0, "reports: nothing is 0, one is itself");
   Check(GetMedian(reports) == 14.0, "reports: one with another frame's end doesn't change the latency");
}
} // namespace

int main()
{
   TestPacer();
   TestPacerAtGameStart();
   TestStartDelay();
   TestGameFrames();
   TestGameFramesLifetime();
   TestLimiter();
   TestMedian();
   TestReflexOrder();
   TestReflexAtGameStart();
   TestReflexOwners();
   TestFrameGeneration();
   TestPolicy();
   std::printf("%d failed\n", failures);
   return failures;
}
