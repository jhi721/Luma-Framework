#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <variant>

#include <Windows.h>
#include <d3d11_4.h>
#include <d3d12.h>

#include "Effects/LowLatency/FramePacer.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
struct VulkanPresent;

// What a swapchain presents with
using PresentQueue = std::variant<ID3D11Device*, ID3D12CommandQueue*, VulkanPresent*>;

// The GPU's end of each frame, by the API's fences
class FrameEnds
{
public:
   virtual ~FrameEnds() = default;

   // Presenting thread: the GPU getting here is frame `id`'s end. False if it won't be known.
   virtual bool Signal(const PresentQueue& queue, uint64_t id) = 0;
   // Another thread, for one ID after the other, signaled or not yet: false on the stop event or without the device
   virtual bool Wait(uint64_t id, HANDLE stop_event) = 0;
};

// Runs FramePacer on the game's presents. A fence is signaled at the end of each frame, and a thread takes the time the GPU reached it
// at, as fences don't tell that themselves.
class PresentPacer
{
public:
   PresentPacer() = default;
   ~PresentPacer();
   PresentPacer(const PresentPacer&) = delete;
   PresentPacer& operator=(const PresentPacer&) = delete;

   // Right before the present, once Luma submitted its last work. Its thread and fence start at the first call.
   void BeginPresent(const PresentQueue& queue);
   // Right after it returned: sleeps until the game should start its next frame, if BeginPresent ran for this one
   void FinishPresent();
   // The next present starts it again. On Vulkan it waits for the GPU's end of the last one.
   void Stop();

   // Fences don't work here (Windows older than 10 1703, for D3D11). Known after the first present.
   bool IsUnsupported() const { return unsupported; }

   // Averages of the last frames: a frame's start (after the sleep) to the GPU's end of it, and the sleep with its wait for the GPU
   double GetLatencyMs() const { return latency_ms; }

   double GetSleepMs() const { return sleep_ms; }

private:
   bool Start(const PresentQueue& queue);
   void Watch();
   // Bounded, so a removed device can't hang the game
   bool WaitForEnd(uint64_t id);

   std::unique_ptr<FrameEnds> ends;
   std::thread watcher;
   HANDLE stop_event = nullptr;
   HANDLE ended_event = nullptr;
   std::array<std::atomic<double>, 8> ends_ms = {}; // By frame, the present only reads the one before the last
   std::atomic<uint64_t> ended_id = 0;

   // The presenting thread's
   FramePacer pacer;
   uint64_t frame_id = 0; // The last one signaled
   bool signaled = false;
   std::atomic<bool> unsupported = false; // Read by the UI
   double start_ms = 0.0;
   double present_ms = 0.0;
   double previous_start_ms = 0.0;
   double latency_ms = 0.0;
   double sleep_ms = 0.0;
};
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
