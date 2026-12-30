#pragma once

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>

#include "Common/StripedCounter.hpp"

// What the game does with its API, for porting research: a report of the API's own (D3D12Stats, VulkanStats) and what they share
namespace Luma {
namespace Trace {
namespace Stats {
// A device of an API with stats was seen: there is something to write
bool HasData();
// Presenting thread; queues the API's report on a job and returns its path
std::filesystem::path Write();

// ---- For the reports ----

std::string Quote(std::string_view text);

template <typename Map>
std::string ToObject(const Map& map)
{
   std::string text = "{";
   for (const auto& [key, value] : map)
      text += std::format("{}{}: {}", text.size() > 1 ? ", " : "", Quote(key), value);
   return text + "}";
}

// What a report counts, per frame. `Counter` ends with RecordingThreads and Count.
template <typename Counter>
class FrameCounters
{
   static constexpr size_t COUNT = size_t(Counter::Count);

public:
   explicit FrameCounters(const std::array<std::string_view, COUNT>& names)
       : names(names)
   {
   }

   // Any thread. Nothing is lost when several threads have one stripe.
   void Add(Counter counter, uint64_t value) { stripes[StripedCounter::GetStripe()].current[size_t(counter)].fetch_add(value, std::memory_order_relaxed); }

   // The rest is under the report's mutex

   void AddRecordingThread(uint32_t id) { recording_threads.insert(id); }

   void CountFrame()
   {
      Add(Counter::RecordingThreads, recording_threads.size());
      recording_threads.clear();
      for (size_t i = 0; i < COUNT; i++)
      {
         uint64_t value = 0;
         for (Stripe& stripe : stripes)
            value += stripe.current[i].exchange(0, std::memory_order_relaxed);
         totals[i] += value;
         maxima[i] = std::max(maxima[i], value);
      }
      frames++;
   }

   uint64_t GetFrames() const { return frames; }

   // The report's lines
   std::string Describe() const
   {
      std::map<std::string, std::string> averages;
      std::map<std::string, uint64_t> peaks;
      for (size_t i = 0; i < COUNT; i++)
      {
         averages[std::string(names[i])] = std::format("{:.1f}", frames ? double(totals[i]) / double(frames) : 0.0);
         peaks[std::string(names[i])] = maxima[i];
      }
      return std::format("  \"per_frame_average\": {},\n  \"per_frame_max\": {},\n", ToObject(averages), ToObject(peaks));
   }

private:
   // This frame's, on cache lines that few threads write to: every draw and bind counts here
   struct alignas(64) Stripe
   {
      std::array<std::atomic<uint64_t>, COUNT> current = {};
   };

   std::array<std::string_view, COUNT> names;
   std::array<Stripe, StripedCounter::STRIPES> stripes;
   std::set<uint32_t> recording_threads; // This frame
   std::array<uint64_t, COUNT> totals = {};
   std::array<uint64_t, COUNT> maxima = {};
   uint64_t frames = 0;
};

// Where the shader lists go in a report, filled on the job
inline constexpr std::string_view SHADERS_MARKER = "\x01shaders\x01";
// The game's shaders and which of the replaced ones it created, with a line each
std::string DescribeShaders();
// Writes Luma/Dump/<name> on a job, with what `describe` returns there in the place of SHADERS_MARKER
std::filesystem::path WriteReport(std::wstring_view name, std::string report, std::function<std::string()> describe);
// Presenting thread: whether a frame was captured since the last call with this `written`, which the report is written with
bool HasNewCapture(uint64_t& written);
} // namespace Stats
} // namespace Trace
} // namespace Luma
#endif
