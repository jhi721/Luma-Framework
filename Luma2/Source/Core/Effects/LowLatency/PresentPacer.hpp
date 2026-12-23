#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <thread>
#include <variant>

#include <Windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "Effects/LowLatency/FramePacer.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
// What a swapchain presents with
using PresentQueue = std::variant<ID3D11Device*, ID3D12CommandQueue*>;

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

   // Fences don't work here (Windows older than 10 1703, for D3D11). Known after the first present.
   bool IsUnsupported() const { return unsupported; }

   // Averages of the last frames: a frame's start (after the sleep) to the GPU's end of it, and the sleep with its wait for the GPU
   double GetLatencyMs() const { return latency_ms; }

   double GetSleepMs() const { return sleep_ms; }

private:
   bool Start(const PresentQueue& queue);
   void Stop();
   HRESULT Signal(uint64_t id);
   HRESULT SetEventOnCompletion(uint64_t id);
   uint64_t GetCompletedValue();
   void Watch();
   // Bounded, so a removed device can't hang the game
   bool WaitForEnd(uint64_t id);

   Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context_11;
   Microsoft::WRL::ComPtr<ID3D11Fence> fence_11;
   ID3D12CommandQueue* queue_12 = nullptr; // The present's, alive during it
   Microsoft::WRL::ComPtr<ID3D12Fence> fence_12;
   std::thread watcher;
   HANDLE stop_event = nullptr;
   HANDLE reached_event = nullptr;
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
