#include "Effects/LowLatency/PresentPacer.hpp"

#include <cmath>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace LowLatency {
PresentPacer::~PresentPacer()
{
   Stop();
}

bool PresentPacer::Start(const PresentQueue& queue)
{
   if (ID3D11Device* const* device = std::get_if<ID3D11Device*>(&queue))
   {
      ComPtr<ID3D11Device5> device_5;
      ComPtr<ID3D11DeviceContext> context;
      (*device)->GetImmediateContext(&context);
      if (FAILED((*device)->QueryInterface(IID_PPV_ARGS(&device_5))) || FAILED(context.As(&context_11)) ||
         FAILED(device_5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_11))))
         return false;
   }
   else
   {
      ComPtr<ID3D12Device> device_12;
      if (FAILED(std::get<ID3D12CommandQueue*>(queue)->GetDevice(IID_PPV_ARGS(&device_12))) ||
         FAILED(device_12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_12))))
         return false;
   }
   stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
   reached_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   ended_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   if (!stop_event || !reached_event || !ended_event)
      return false;
   watcher = std::thread(&PresentPacer::Watch, this);
   return true;
}

void PresentPacer::Stop()
{
   if (watcher.joinable())
   {
      SetEvent(stop_event);
      watcher.join();
   }
   for (HANDLE* const event : {&stop_event, &reached_event, &ended_event})
      if (*event)
         CloseHandle(std::exchange(*event, nullptr));
   fence_11.Reset();
   context_11.Reset();
   fence_12.Reset();
}

HRESULT PresentPacer::Signal(uint64_t id)
{
   return fence_11 ? context_11->Signal(fence_11.Get(), id) : queue_12->Signal(fence_12.Get(), id);
}

HRESULT PresentPacer::SetEventOnCompletion(uint64_t id)
{
   return fence_11 ? fence_11->SetEventOnCompletion(id, reached_event) : fence_12->SetEventOnCompletion(id, reached_event);
}

uint64_t PresentPacer::GetCompletedValue()
{
   return fence_11 ? fence_11->GetCompletedValue() : fence_12->GetCompletedValue();
}

void PresentPacer::Watch()
{
   // It has to wake up at once for the times to be right, and does next to nothing
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
   for (uint64_t id = 1; SUCCEEDED(SetEventOnCompletion(id)); id++)
   {
      const std::array events = {stop_event, reached_event};
      if (WaitForMultipleObjects(DWORD(events.size()), events.data(), FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
         return;
      // A removed device completes every value
      if (GetCompletedValue() == UINT64_MAX)
         return;
      ends_ms[id % ends_ms.size()] = GetTimeMs();
      ended_id.store(id, std::memory_order_release);
      SetEvent(ended_event);
   }
}

bool PresentPacer::WaitForEnd(uint64_t id)
{
   constexpr DWORD MAX_WAIT_MS = 100;
   while (ended_id.load(std::memory_order_acquire) < id)
      if (WaitForSingleObject(ended_event, MAX_WAIT_MS) != WAIT_OBJECT_0)
         return false;
   return true;
}

void PresentPacer::BeginPresent(const PresentQueue& queue)
{
   if (unsupported)
      return;
   if (!watcher.joinable() && !Start(queue))
   {
      unsupported = true;
      Stop();
      return;
   }
   if (ID3D12CommandQueue* const* present_queue = std::get_if<ID3D12CommandQueue*>(&queue))
      queue_12 = *present_queue;
   if (SUCCEEDED(Signal(frame_id + 1)))
   {
      frame_id++;
      signaled = true;
   }
   present_ms = GetTimeMs();
}

void PresentPacer::FinishPresent()
{
   constexpr double STATS_SMOOTHING = 0.05;
   const double presented_ms = GetTimeMs();
   const bool paced = std::exchange(signaled, false);
   if (paced && frame_id > 2 && WaitForEnd(frame_id - 1))
   {
      const double previous_end_ms = ends_ms[(frame_id - 1) % ends_ms.size()];
      latency_ms = std::lerp(latency_ms, previous_end_ms - previous_start_ms, STATS_SMOOTHING);
      SleepUntil(pacer.GetNextStartMs(start_ms, present_ms, previous_end_ms));
   }
   previous_start_ms = start_ms;
   start_ms = GetTimeMs();
   sleep_ms = paced ? std::lerp(sleep_ms, start_ms - presented_ms, STATS_SMOOTHING) : 0.0;
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
