#include "Effects/LowLatency/PresentPacer.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include <wrl/client.h>

#include "Effects/LowLatency/Vulkan/VulkanFrameEnds.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace LowLatency {
namespace {
class D3DFrameEnds final : public FrameEnds
{
public:
   ~D3DFrameEnds() override
   {
      if (reached_event)
         CloseHandle(reached_event);
   }

   bool Start(const PresentQueue& queue)
   {
      reached_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (!reached_event)
         return false;
      if (ID3D11Device* const* device = std::get_if<ID3D11Device*>(&queue))
      {
         ComPtr<ID3D11Device5> device_5;
         ComPtr<ID3D11DeviceContext> context;
         (*device)->GetImmediateContext(&context);
         return SUCCEEDED((*device)->QueryInterface(IID_PPV_ARGS(&device_5))) && SUCCEEDED(context.As(&context_11)) &&
            SUCCEEDED(device_5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_11)));
      }
      ComPtr<ID3D12Device> device_12;
      return SUCCEEDED(std::get<ID3D12CommandQueue*>(queue)->GetDevice(IID_PPV_ARGS(&device_12))) &&
         SUCCEEDED(device_12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_12)));
   }

   bool Signal(const PresentQueue& queue, uint64_t id) override
   {
      return SUCCEEDED(fence_11 ? context_11->Signal(fence_11.Get(), id) : std::get<ID3D12CommandQueue*>(queue)->Signal(fence_12.Get(), id));
   }

   bool Wait(uint64_t id, HANDLE stop_event) override
   {
      if (FAILED(fence_11 ? fence_11->SetEventOnCompletion(id, reached_event) : fence_12->SetEventOnCompletion(id, reached_event)))
         return false;
      const std::array events = {stop_event, reached_event};
      if (WaitForMultipleObjects(DWORD(events.size()), events.data(), FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
         return false;
      // A removed device completes every value
      return (fence_11 ? fence_11->GetCompletedValue() : fence_12->GetCompletedValue()) != UINT64_MAX;
   }

private:
   ComPtr<ID3D11DeviceContext4> context_11;
   ComPtr<ID3D11Fence> fence_11;
   ComPtr<ID3D12Fence> fence_12;
   HANDLE reached_event = nullptr;
};

// Null if fences don't work here
std::unique_ptr<FrameEnds> CreateFrameEnds(const PresentQueue& queue)
{
   if (VulkanPresent* const* present = std::get_if<VulkanPresent*>(&queue))
      return VulkanFrameEnds::Create((*present)->dispatch);
   auto ends = std::make_unique<D3DFrameEnds>();
   if (!ends->Start(queue))
      return nullptr;
   return ends;
}
} // namespace

PresentPacer::~PresentPacer()
{
   Stop();
}

bool PresentPacer::Start(const PresentQueue& queue)
{
   ends = CreateFrameEnds(queue);
   stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
   ended_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   if (!ends || !stop_event || !ended_event)
      return false;
   // The new fences count from the start
   frame_id = 0;
   ended_id = 0;
   presented_id = 0;
   measured_id = 0;
   pacer = {};
   start_delay = {};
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
   for (HANDLE* const event : {&stop_event, &ended_event})
      if (*event)
         CloseHandle(std::exchange(*event, nullptr));
   ends.reset();
   signaled = false;
   ended_id = 0;
}

void PresentPacer::Watch()
{
   // It has to wake up at once for the times to be right, and does next to nothing
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
   for (uint64_t id = 1; ends->Wait(id, stop_event); id++)
   {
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

void PresentPacer::BeginPresent(const PresentQueue& queue, std::optional<double> game_start_ms)
{
   if (unsupported)
      return;
   if (!watcher.joinable() && !Start(queue))
   {
      unsupported = true;
      Stop();
      return;
   }
   if (game_start_ms)
   {
      const size_t next = (frame_id + 1) % starts_ms.size();
      starts_ms[next] = *game_start_ms;
      presents_ms[next] = GetTimeMs();
   }
   if (ends->Signal(queue, frame_id + 1))
   {
      frame_id++;
      signaled = !game_start_ms;
      presented_id.store(frame_id, std::memory_order_release);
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
      latency_ms = std::lerp(latency_ms.load(), previous_end_ms - previous_start_ms, STATS_SMOOTHING);
      SleepUntil(pacer.GetNextStartMs(start_ms, present_ms, previous_end_ms));
   }
   previous_start_ms = start_ms;
   start_ms = GetTimeMs();
   sleep_ms = paced ? std::lerp(sleep_ms, start_ms - presented_ms, STATS_SMOOTHING) : 0.0;
}

void PresentPacer::WaitForStart(uint32_t frames_ahead, double earliest_ms)
{
   constexpr double STATS_SMOOTHING = 0.05;
   constexpr uint64_t MAX_MEASURED = 4; // Older ones can be written over meanwhile
   constexpr uint64_t MAX_QUEUED = 8; // With more of them the last end is too old to tell the next one
   const uint64_t ended = ended_id.load(std::memory_order_acquire);
   const uint64_t presented = std::max(presented_id.load(std::memory_order_acquire), ended);
   for (uint64_t id = std::max(measured_id, ended - std::min(ended, MAX_MEASURED)) + 1; id <= ended; id++)
   {
      const size_t index = id % ends_ms.size();
      const double frame_start_ms = starts_ms[index];
      if (frame_start_ms <= 0.0)
         continue;
      const double end_ms = ends_ms[index];
      pacer.AddFrame(frame_start_ms, presents_ms[index], end_ms);
      latency_ms = std::lerp(latency_ms.load(), end_ms - frame_start_ms, STATS_SMOOTHING);
   }
   measured_id = ended;
   double until_ms = earliest_ms;
   if (const uint64_t queued = presented - ended + frames_ahead; queued <= MAX_QUEUED)
      until_ms = std::max(until_ms, pacer.GetQueuedStartMs(uint32_t(queued)));
   SleepUntil(until_ms);
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
