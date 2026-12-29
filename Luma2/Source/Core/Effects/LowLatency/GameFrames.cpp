#include "Effects/LowLatency/GameFrames.hpp"

#include <algorithm>
#include <cmath>

namespace Luma {
namespace Effects {
namespace LowLatency {
namespace {
// The one that is presented next, and the one the game's thread is at
constexpr size_t MAX_FRAMES = 2;
} // namespace

GameFrame* GameFrames::Find(uint64_t number)
{
   const auto it = std::ranges::find(frames, number, &GameFrame::number);
   return it != frames.end() ? &*it : nullptr;
}

std::optional<GameFrames::Start> GameFrames::BeginStart(double now_ms)
{
   is_used.store(true, std::memory_order_relaxed);
   std::scoped_lock lock(mutex);
   if (!device || holds != 0)
      return std::nullopt;
   calls++;
   if (!frames.empty() && !frames.back().has_call)
   {
      frames.back().has_call = true;
      return std::nullopt;
   }
   if (waiter != Waiter::None)
      return std::nullopt;
   if (calls == 2 && !frames.empty())
   {
      constexpr uint32_t CHECKS = 8;
      checks = CHECKS;
      first_error_ms = second_error_ms = 0.0;
   }
   while (frames.size() >= MAX_FRAMES)
   {
      frames.pop_front(); // Given up
      checks = 0;
   }
   const Start start = {.number = ++last_number, .device = device, .frames_ahead = uint32_t(frames.size())};
   constexpr uint32_t MAX_CALLS = 2;
   const bool is_presenting = calls <= MAX_CALLS;
   frames.push_back({.number = start.number, .start_ms = is_presenting ? 0.0 : now_ms, .has_call = true});
   if (!is_presenting)
      return std::nullopt;
   waiter = Waiter::Game;
   return start;
}

void GameFrames::EndStart(const GameFrame& started)
{
   {
      std::scoped_lock lock(mutex);
      if (GameFrame* const frame = Find(started.number))
      {
         *frame = started;
         frame->has_call = true;
      }
      waiter = Waiter::None;
   }
   waited.notify_all();
}

void GameFrames::DropAbandoned(double now_ms)
{
   // One that still waits can't be the one that is presented
   if (frames.size() < MAX_FRAMES || frames.back().start_ms == 0.0 || average_ms <= 0.0)
      checks = 0;
   if (checks == 0)
      return;
   const auto get_error_ms = [&](const GameFrame& frame) { return std::min(std::abs(now_ms - frame.start_ms - average_ms), average_ms); };
   first_error_ms += get_error_ms(frames.front());
   second_error_ms += get_error_ms(frames.back());
   if (--checks == 0 && second_error_ms < first_error_ms)
      frames.pop_front();
}

bool GameFrames::BeginPresent(const void* new_device, double now_ms)
{
   if (!IsUsed())
      return false;
   std::scoped_lock lock(mutex);
   if (device != new_device)
   {
      constexpr double IDLE_MS = 1000.0;
      if (device && (waiter != Waiter::None || present || now_ms - last_present_ms < IDLE_MS))
         return false;
      device = new_device;
      frames.clear();
      average_ms = 0.0;
   }
   last_present_ms = now_ms;
   DropAbandoned(now_ms);
   calls = 0;
   Present& current = present.emplace();
   if (!frames.empty() && frames.front().start_ms != 0.0)
   {
      current.frame = frames.front();
      frames.pop_front();
   }
   if (current.frame && current.frame->has_call && !current.frame->started_by_present && checks == 0)
   {
      constexpr double SMOOTHING = 0.1;
      const double frame_ms = now_ms - current.frame->start_ms;
      average_ms = average_ms > 0.0 ? std::lerp(average_ms, frame_ms, SMOOTHING) : frame_ms;
   }
   current.waits = !(current.frame && current.frame->has_call) && waiter == Waiter::None;
   if (current.waits)
   {
      waiter = Waiter::Present;
      current.next_number = ++last_number;
      frames.push_back({.number = current.next_number, .started_by_present = true});
   }
   return true;
}

std::optional<GameFrames::Present> GameFrames::FindPresent(const void* of_device)
{
   if (!IsUsed())
      return std::nullopt;
   std::scoped_lock lock(mutex);
   return device == of_device ? present : std::nullopt;
}

void GameFrames::EndPresent(const void* of_device, double start_ms)
{
   std::scoped_lock lock(mutex);
   if (device != of_device || !present)
      return;
   if (present->waits)
   {
      if (GameFrame* const frame = Find(present->next_number))
         frame->start_ms = start_ms;
      waiter = Waiter::None;
   }
   present.reset();
}

void GameFrames::WaitForGame(std::unique_lock<std::mutex>& lock, const void* of_device)
{
   waited.wait(lock, [&] { return device != of_device || waiter != Waiter::Game; });
}

void GameFrames::Forget(const void* of_device)
{
   std::unique_lock lock(mutex);
   WaitForGame(lock, of_device);
   if (!of_device || device != of_device)
      return;
   device = nullptr;
   waiter = Waiter::None;
   frames.clear();
   present.reset();
   average_ms = 0.0;
   checks = 0;
}

GameFrames::Hold::Hold(GameFrames& frames, const void* device) : frames(frames)
{
   std::unique_lock lock(frames.mutex);
   frames.holds++;
   frames.WaitForGame(lock, device);
}

GameFrames::Hold::~Hold()
{
   std::scoped_lock lock(frames.mutex);
   frames.holds--;
}

GameFrames& GetGameFrames()
{
   static auto* const FRAMES = new GameFrames(); // Never destroyed: the game's threads can outlive it
   return *FRAMES;
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
