#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>

namespace Luma {
namespace Effects {
namespace LowLatency {
// A frame that has started and isn't presented yet
struct GameFrame
{
   uint64_t number = 0;
   // Those its simulation start was marked with, 0 without one
   uint64_t reflex_id = 0;
   uint64_t fg_id = 0; // Frame generation's
   double start_ms = 0.0; // 0 while it waits
   bool has_call = false; // The game called for it
   bool started_by_present = false; // The present before it waited, and marked it
};

// Which frame a present shows, and who waits before the next one, for a game that tells where its frames start (StartGameFrame): the game's
// call, or the present when the game didn't call since the last one. Never both, as whoever comes second finds the other one waiting. The call
// runs on the game's thread before, during or after the present of the frame before it, never earlier: at most one frame is queued. No lock is
// held while someone waits.
class GameFrames
{
public:
   struct Start
   {
      uint64_t number = 0;
      const void* device = nullptr;
      uint32_t frames_ahead = 0; // Started before it and not presented yet
   };

   struct Present
   {
      std::optional<GameFrame> frame; // None when it isn't known which one it shows
      bool waits = true; // After it, for the next frame
      uint64_t next_number = 0; // Of that one
   };

   // The game has called once
   bool IsUsed() const { return is_used.load(std::memory_order_relaxed); }

   // ---- The game's thread ----

   // Nothing when this call doesn't wait: before the first present after the first call, after a present that waited, while one waits, and when the
   // game isn't presenting (its third call since the last present). Otherwise EndStart has to follow, with the frame's number.
   std::optional<Start> BeginStart(double now_ms);
   void EndStart(const GameFrame& started);

   // ---- The presenting thread ----

   // False when the present isn't one of the game's frames: it doesn't call, or it presents with another device. EndPresent has to follow otherwise.
   bool BeginPresent(const void* device, double now_ms);
   // Between the two
   std::optional<Present> FindPresent(const void* device);
   // `start_ms`: the next frame's, if the present waited
   void EndPresent(const void* device, double start_ms);

   // ---- Any thread ----

   // Waits for the end of the game's wait (bounded), and drops its frames: what the wait uses can go. The device's next present starts over.
   void Forget(const void* device);

   // The same for as long as it lives, without dropping them
   class Hold
   {
   public:
      Hold(GameFrames& frames, const void* device);
      ~Hold();
      Hold(const Hold&) = delete;
      Hold& operator=(const Hold&) = delete;

   private:
      GameFrames& frames;
   };

private:
   enum class Waiter : uint8_t
   {
      None,
      Game,
      Present,
   };

   void DropAbandoned(double now_ms);
   void WaitForGame(std::unique_lock<std::mutex>& lock, const void* of_device);
   GameFrame* Find(uint64_t number);

   std::atomic<bool> is_used = false;
   std::mutex mutex; // Of the rest
   std::condition_variable waited;
   const void* device = nullptr;
   Waiter waiter = Waiter::None;
   uint32_t holds = 0;
   std::deque<GameFrame> frames; // In the order of their starts
   uint64_t last_number = 0;
   std::optional<Present> present;
   double last_present_ms = 0.0;
   uint32_t calls = 0; // Since the last present
   // Two calls without a present between: the game got a frame ahead, or gave the first one up. How long its frames take, from the start to
   // the present, tells which.
   uint32_t checks = 0; // Presents left that look at it
   double average_ms = 0.0;
   double first_error_ms = 0.0, second_error_ms = 0.0;
};

GameFrames& GetGameFrames();
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
