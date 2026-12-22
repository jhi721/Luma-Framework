#pragma once

// Runs "FramePacer" on the game's own presents, for the graphics cards without NVIDIA Reflex (see "UsesPresentPacer()").
// A fence is signaled at the end of each frame, and a thread takes the time the GPU reached it at, as fences don't tell that themselves.
#if ENABLE_REFLEX
#include "frame_pacer.h"

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <thread>
#include <utility>

class PresentPacer
{
public:
#if DX12
   using Queue = ID3D12CommandQueue;
#else
   using Queue = ID3D11DeviceContext; // The immediate one
#endif

   PresentPacer() = default;
   PresentPacer(const PresentPacer&) = delete;
   PresentPacer& operator=(const PresentPacer&) = delete;
   ~PresentPacer()
   {
      Stop();
   }

   // Right before the present, once Luma submitted its last work.
   // ponytail: ReShade's effects come after this, so with heavy ones the next frame starts earlier than it could. It would have to move to "OnReShadePresent()" to cover them.
   void OnPresent(Queue* queue)
   {
      if (is_unsupported)
      {
         return;
      }
      if (!watcher.joinable() && !Start(queue))
      {
         is_unsupported = true;
         Stop();
         return;
      }
#if DX12
      const HRESULT result = queue->Signal(fence.Get(), frame_id + 1);
#else
      const HRESULT result = context->Signal(fence.Get(), frame_id + 1);
#endif
      if (SUCCEEDED(result))
      {
         frame_id++;
         is_signaled = true;
      }
      present_ms = FramePacer::GetTimeMs();
   }

   // Right after the present returned: sleeps until the game should start its next frame.
   void OnFinishPresent()
   {
      const double presented_ms = FramePacer::GetTimeMs();
      if (std::exchange(is_signaled, false))
      {
         double next_start_ms = 0.0;
         if (frame_id > 2 && WaitForEnd(frame_id - 1))
         {
            const double previous_end_ms = ends_ms[(frame_id - 1) % std::size(ends_ms)];
            next_start_ms = pacer.GetNextStartMs(start_ms, present_ms, previous_end_ms);
#if DEVELOPMENT
            latency_ms = std::lerp(latency_ms, previous_end_ms - previous_start_ms, STATS_SMOOTHING);
#endif
         }
         FramePacer::SleepUntil(next_start_ms);
      }
#if DEVELOPMENT
      previous_start_ms = start_ms;
#endif
      start_ms = FramePacer::GetTimeMs();
#if DEVELOPMENT
      sleep_ms = std::lerp(sleep_ms, start_ms - presented_ms, STATS_SMOOTHING);
#endif
   }

   // When the device is destroyed: the thread runs the addon's code
   void Stop()
   {
      if (watcher.joinable())
      {
         SetEvent(stop_event);
         watcher.join();
      }
      for (HANDLE* const event : {&stop_event, &reached_event, &ended_event})
      {
         if (*event)
         {
            CloseHandle(std::exchange(*event, nullptr));
         }
      }
      fence.Reset();
#if DX11
      context.Reset();
#endif
   }

   // Whether fences don't work here (Windows older than 10 1703, for D3D11). Only known after the first present.
   bool IsUnsupported() const
   {
      return is_unsupported;
   }

#if DEVELOPMENT
   // Averages of the last frames
   double latency_ms = 0.0; // A frame's start (after the sleep) to the GPU's end of it
   double sleep_ms = 0.0;   // The wait for the GPU included
#endif

private:
#if DEVELOPMENT
   static constexpr double STATS_SMOOTHING = 0.05;
#endif

   bool Start(Queue* queue)
   {
#if DX12
      Microsoft::WRL::ComPtr<ID3D12Device> device;
      if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
      {
         return false;
      }
#else
      Microsoft::WRL::ComPtr<ID3D11Device> device;
      Microsoft::WRL::ComPtr<ID3D11Device5> device_5;
      queue->GetDevice(&device);
      if (FAILED(device.As(&device_5)) || FAILED(queue->QueryInterface(IID_PPV_ARGS(&context))) || FAILED(device_5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
      {
         return false;
      }
#endif
      stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      reached_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      ended_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (!stop_event || !reached_event || !ended_event)
      {
         return false;
      }
      watcher = std::thread(&PresentPacer::Watch, this);
      return true;
   }

   // The thread's
   void Watch()
   {
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL); // It has to wake up at once for the times to be right, and does next to nothing
      for (uint64_t id = 1; SUCCEEDED(fence->SetEventOnCompletion(id, reached_event)); id++)
      {
         const HANDLE events[] = {stop_event, reached_event};
         if (WaitForMultipleObjects(DWORD(std::size(events)), events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
         {
            return;
         }
         // A removed device completes every value
         if (fence->GetCompletedValue() == UINT64_MAX)
         {
            return;
         }
         ends_ms[id % std::size(ends_ms)] = FramePacer::GetTimeMs();
         ended_id.store(id, std::memory_order_release);
         SetEvent(ended_event);
      }
   }

   // Until the GPU finished the frame. Bounded, so a removed device can't hang the game.
   bool WaitForEnd(uint64_t id)
   {
      while (ended_id.load(std::memory_order_acquire) < id)
      {
         constexpr DWORD MAX_WAIT_MS = 100;
         if (WaitForSingleObject(ended_event, MAX_WAIT_MS) != WAIT_OBJECT_0)
         {
            return false;
         }
      }
      return true;
   }

#if DX12
   Microsoft::WRL::ComPtr<ID3D12Fence> fence;
#else
   Microsoft::WRL::ComPtr<ID3D11Fence> fence;
   Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context;
#endif
   std::thread watcher;
   HANDLE stop_event = nullptr, reached_event = nullptr, ended_event = nullptr;
   std::atomic<double> ends_ms[8] = {}; // By frame, the present only reads the one before the last
   std::atomic<uint64_t> ended_id = 0;

   // The presenting thread's
   FramePacer pacer;
   uint64_t frame_id = 0; // The last one signaled
   bool is_signaled = false;
   std::atomic<bool> is_unsupported = false;
   double start_ms = 0.0, present_ms = 0.0; // Of the current frame
#if DEVELOPMENT
   double previous_start_ms = 0.0;
#endif
};
#endif // ENABLE_REFLEX
