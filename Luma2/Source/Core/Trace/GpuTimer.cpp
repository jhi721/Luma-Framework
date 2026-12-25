#include "Trace/GpuTimer.hpp"
#include "Trace/GpuTimerInternal.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>

#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Trace {
namespace GpuTimer {
namespace {
constexpr size_t SLOTS = 16;

struct Queries11
{
   ComPtr<ID3D11Query> disjoint;
   ComPtr<ID3D11Query> start;
   ComPtr<ID3D11Query> end;
   bool pending = false;
};

// Presenting thread only
struct Timer11
{
   ComPtr<ID3D11Device> device;
   std::array<Queries11, SLOTS> slots;
   std::optional<size_t> open; // Its frame is being drawn
   size_t next = 0; // The oldest once the ring is full
};

struct Timer12
{
   ComPtr<ID3D12CommandQueue> queue;
   std::array<ComPtr<ID3D12CommandAllocator>, SLOTS> allocators;
   ComPtr<ID3D12GraphicsCommandList> command_list;
   ComPtr<ID3D12QueryHeap> heap;
   ComPtr<ID3D12Resource> readback;
   ComPtr<ID3D12Fence> fence;
   uint64_t frequency = 0;
   std::array<uint64_t, SLOTS> presents = {}; // Whose timestamp the slot holds, 0 for a free one. Its fence value too.
   uint64_t present = 0;
   std::optional<std::pair<uint64_t, uint64_t>> last_read; // Present and its ticks
};

std::atomic<bool> running = false;
std::atomic<bool> allocated = false;
std::atomic<uint64_t> measurement = 0;
Timer11 timer11;
Timer12 timer12;
uint64_t timed_measurement = 0; // The one the timers are of

// Never held with another lock
std::mutex mutex;
Frames frames;

using Internal::AddFrame;

void SetDevice(Device device)
{
   std::scoped_lock lock(mutex);
   frames.device = device;
}

void Collect(Timer11& timer, ID3D11DeviceContext* context)
{
   // Oldest first, so the frames stay in order
   for (size_t i = 0; i < SLOTS; i++)
   {
      Queries11& queries = timer.slots[(timer.next + i) % SLOTS];
      if (!queries.pending)
         continue;
      D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint = {};
      UINT64 start = 0;
      UINT64 end = 0;
      if (context->GetData(queries.disjoint.Get(), &disjoint, sizeof(disjoint), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
         context->GetData(queries.start.Get(), &start, sizeof(start), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
         context->GetData(queries.end.Get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
         return;
      queries.pending = false;
      AddFrame(disjoint.Disjoint || disjoint.Frequency == 0 ? std::nullopt : std::optional(1000.0 * double(end - start) / double(disjoint.Frequency)));
   }
}

bool Create(Timer12& timer, ID3D12CommandQueue* queue)
{
   timer = {.queue = queue};
   ComPtr<ID3D12Device> device;
   if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))))
      return false;
   SetDevice(device.Get());
   const D3D12_COMMAND_LIST_TYPE type = queue->GetDesc().Type;
   if (FAILED(queue->GetTimestampFrequency(&timer.frequency)))
      return false;
   for (ComPtr<ID3D12CommandAllocator>& allocator : timer.allocators)
   {
      if (FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))))
         return false;
   }
   const D3D12_QUERY_HEAP_DESC heap_desc = {.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = UINT(SLOTS)};
   const D3D12_HEAP_PROPERTIES readback_heap = {.Type = D3D12_HEAP_TYPE_READBACK};
   const D3D12_RESOURCE_DESC buffer_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
      .Width = SLOTS * sizeof(uint64_t),
      .Height = 1,
      .DepthOrArraySize = 1,
      .MipLevels = 1,
      .SampleDesc = {1, 0},
      .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   return SUCCEEDED(device->CreateCommandList(0, type, timer.allocators[0].Get(), nullptr, IID_PPV_ARGS(&timer.command_list))) &&
      SUCCEEDED(timer.command_list->Close()) && SUCCEEDED(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&timer.heap))) &&
      SUCCEEDED(device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&timer.readback))) &&
      SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&timer.fence)));
}

void Collect(Timer12& timer)
{
   const uint64_t completed = timer.fence->GetCompletedValue();
   void* mapped = nullptr;
   if (FAILED(timer.readback->Map(0, nullptr, &mapped)))
      return;
   const auto* ticks = static_cast<const uint64_t*>(mapped);
   for (size_t i = 0; i < SLOTS; i++)
   {
      // Oldest first: the slot of present n is n % SLOTS
      const size_t slot = size_t(timer.present + 1 + i) % SLOTS;
      const uint64_t present = timer.presents[slot];
      if (present == 0 || present > completed)
         continue;
      timer.presents[slot] = 0;
      if (timer.last_read && timer.last_read->first + 1 == present)
         AddFrame(1000.0 * double(ticks[slot] - timer.last_read->second) / double(timer.frequency));
      timer.last_read = {present, ticks[slot]};
   }
   const D3D12_RANGE nothing_written = {};
   timer.readback->Unmap(0, &nothing_written);
}
} // namespace

namespace Internal {
bool IsRunning()
{
   return running;
}

bool IsStale()
{
   return timed_measurement != measurement;
}

void Begin(Device device)
{
   timed_measurement = measurement;
   allocated = true;
   SetDevice(device);
}

void End()
{
   allocated = false;
}

void AddFrame(std::optional<double> milliseconds)
{
   std::scoped_lock lock(mutex);
   if (IsStale())
      return;
   if (milliseconds)
      frames.milliseconds.push_back(*milliseconds);
   else
      frames.disjoint++;
}
} // namespace Internal

void Start()
{
   std::scoped_lock lock(mutex);
   frames = {};
   measurement++;
   running = true;
}

void Stop()
{
   running = false;
}

Frames GetFrames()
{
   std::scoped_lock lock(mutex);
   return frames;
}

bool IsNeeded()
{
   return running.load(std::memory_order_relaxed) || allocated.load(std::memory_order_relaxed);
}

void Mark(ID3D11Device* device)
{
   ComPtr<ID3D11DeviceContext> context;
   device->GetImmediateContext(&context);
   if (timer11.open)
   {
      if (timer11.device.Get() != device)
         return; // Another device's present
      Queries11& queries = timer11.slots[*timer11.open];
      context->End(queries.end.Get());
      context->End(queries.disjoint.Get());
      queries.pending = true;
      timer11.open.reset();
   }
   if (timer11.device)
      Collect(timer11, context.Get());
   if (!running)
   {
      timer11 = {};
      allocated = false;
      return;
   }
   if (timer11.device.Get() != device || timed_measurement != measurement)
   {
      timer11 = {.device = device};
      timed_measurement = measurement;
      SetDevice(device);
      allocated = true;
   }
   Queries11& queries = timer11.slots[timer11.next];
   if (queries.pending)
      return; // The GPU is a whole ring behind
   const D3D11_QUERY_DESC disjoint_desc = {.Query = D3D11_QUERY_TIMESTAMP_DISJOINT};
   const D3D11_QUERY_DESC timestamp_desc = {.Query = D3D11_QUERY_TIMESTAMP};
   if (!queries.end && (FAILED(device->CreateQuery(&disjoint_desc, &queries.disjoint)) || FAILED(device->CreateQuery(&timestamp_desc, &queries.start)) || FAILED(device->CreateQuery(&timestamp_desc, &queries.end))))
   {
      queries = {};
      return;
   }
   context->Begin(queries.disjoint.Get());
   context->End(queries.start.Get());
   timer11.open = timer11.next;
   timer11.next = (timer11.next + 1) % SLOTS;
}

void Mark(ID3D12CommandQueue* queue)
{
   if (timer12.queue && timer12.queue.Get() != queue && running && timed_measurement == measurement)
      return; // Another swapchain's present
   if (!running || (timer12.queue && timed_measurement != measurement))
   {
      // The GPU may still write the queries: a null event blocks until then
      if (timer12.fence && timer12.present != 0)
         timer12.fence->SetEventOnCompletion(timer12.present, nullptr);
      timer12 = {};
      allocated = false;
      if (!running)
         return;
   }
   if (!timer12.queue)
   {
      timed_measurement = measurement;
      allocated = true;
      if (!Create(timer12, queue))
      {
         // Its CPU frame times are still worth having
         timer12 = {};
         timer12.queue = queue;
         return;
      }
   }
   if (!timer12.fence)
      return;
   Collect(timer12);
   timer12.present++;
   const size_t slot = size_t(timer12.present % SLOTS);
   if (timer12.presents[slot] != 0)
   {
      // The GPU is a whole ring behind: the fence still has to pass this present's value
      queue->Signal(timer12.fence.Get(), timer12.present);
      return;
   }
   timer12.allocators[slot]->Reset();
   timer12.command_list->Reset(timer12.allocators[slot].Get(), nullptr);
   timer12.command_list->EndQuery(timer12.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot));
   timer12.command_list->ResolveQueryData(timer12.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(slot), 1, timer12.readback.Get(), slot * sizeof(uint64_t));
   timer12.command_list->Close();
   ID3D12CommandList* const command_lists[] = {timer12.command_list.Get()};
   queue->ExecuteCommandLists(1, command_lists);
   queue->Signal(timer12.fence.Get(), timer12.present);
   timer12.presents[slot] = timer12.present;
}
} // namespace GpuTimer
} // namespace Trace
} // namespace Luma
#endif
