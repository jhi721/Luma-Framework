#include "Resources/D3D12/D3D12Descriptors.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D12/D3D12HeapTable.hpp"

namespace Luma {
namespace Resources {
namespace Descriptors {
namespace D3D12 {
namespace {
struct Heap
{
   uint64_t cpu_start = 0;
   uint64_t gpu_start = 0; // 0 for a heap that isn't shader visible
   uint32_t count = 0;
   uint32_t increment = 0;
   DescriptorArray<Descriptor> descriptors;

   Heap(uint32_t count, uint32_t increment) : count(count), increment(increment), descriptors(count) {}

   uint32_t GetIndex(uint64_t handle) const { return uint32_t((handle - cpu_start) / increment); }
};

struct ByGpuAddress;

HeapTable<Heap> by_cpu;
HeapTable<Heap, ByGpuAddress> by_gpu; // The shader-visible ones

// In the heap's private data: its table goes with it
struct HeapState
{
   std::shared_ptr<Heap> heap;

   ~HeapState()
   {
      by_cpu.Remove(heap.get());
      if (heap->gpu_start)
         by_gpu.Remove(heap.get());
   }
};

// Never held with another lock
std::shared_mutex resources_mutex;
std::unordered_map<const void*, ResourceInfo> resources;
std::map<uint64_t, const void*> buffers; // By GPU address
std::atomic<uint64_t> next_id = 1;
std::atomic<uint64_t> buffers_version = 1; // Changes with `buffers`

// In the resource's private data: it's forgotten with it
struct ResourceState
{
   static constexpr size_t CACHE_SIZE = 256;

   const void* resource = nullptr;
   uint64_t id = 0;

   ~ResourceState()
   {
      std::scoped_lock lock(resources_mutex);
      const auto it = resources.find(resource);
      if (it == resources.end() || it->second.id != id)
         return;
      if (it->second.address)
      {
         buffers.erase(it->second.address);
         buffers_version.fetch_add(1, std::memory_order_release);
      }
      resources.erase(it);
   }
};

uint64_t GetResourceId(ID3D12Resource* resource)
{
   const ResourceState* state = resource ? Hooks::Lifetime::GetStateCached<ResourceState>(resource) : nullptr;
   return state ? state->id : 0;
}
} // namespace

void TrackResource(ID3D12Resource* resource)
{
   if (!resource || Hooks::Lifetime::GetState<ResourceState>(resource))
      return;
   ResourceInfo info = {.id = next_id++, .resource = resource, .desc = resource->GetDesc()};
   D3D12_HEAP_PROPERTIES properties = {};
   if (SUCCEEDED(resource->GetHeapProperties(&properties, nullptr)))
      info.heap_type = properties.Type;
   if (info.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
   {
      info.address = resource->GetGPUVirtualAddress();
      // Mapping an upload heap buffer for good is allowed, and the game's own maps get the same address
      void* mapped = nullptr;
      const D3D12_RANGE nothing_read = {0, 0};
      if (info.heap_type == D3D12_HEAP_TYPE_UPLOAD && SUCCEEDED(resource->Map(0, &nothing_read, &mapped)))
         info.mapped = static_cast<const std::byte*>(mapped);
   }
   if (!Hooks::Lifetime::SetState<ResourceState>(resource, resource, info.id))
      return;
   std::scoped_lock lock(resources_mutex);
   resources[resource] = info;
   if (info.address)
   {
      buffers[info.address] = resource;
      buffers_version.fetch_add(1, std::memory_order_release);
   }
}

std::optional<ResourceInfo> FindResource(const ID3D12Resource* resource)
{
   std::shared_lock lock(resources_mutex);
   const auto it = resources.find(resource);
   return it != resources.end() ? std::optional(it->second) : std::nullopt;
}

std::optional<ResourceInfo> FindBuffer(D3D12_GPU_VIRTUAL_ADDRESS address)
{
   struct Found
   {
      ResourceInfo info;
      D3D12_GPU_VIRTUAL_ADDRESS end = 0; // Of its range, or where another buffer in it starts
   };

   // Draws read their cbuffers from the same few buffers
   struct Seen
   {
      uint64_t version = 0;
      std::array<Found, 4> buffers;
      size_t next = 0;
   };

   thread_local Seen seen;
   const uint64_t version = buffers_version.load(std::memory_order_acquire);
   if (seen.version != version)
      seen = {.version = version};
   for (const Found& found : seen.buffers)
   {
      if (address >= found.info.address && address < found.end)
         return found.info;
   }
   std::shared_lock lock(resources_mutex);
   auto it = buffers.upper_bound(address);
   if (it == buffers.begin())
      return std::nullopt;
   const D3D12_GPU_VIRTUAL_ADDRESS next_start = it != buffers.end() ? it->first : UINT64_MAX;
   --it;
   const ResourceInfo& info = resources.at(it->second);
   if (address >= info.address + info.desc.Width)
      return std::nullopt;
   seen.buffers[seen.next++ % seen.buffers.size()] = {info, std::min<uint64_t>(info.address + info.desc.Width, next_start)};
   return info;
}

void TrackHeap(ID3D12Device* device, ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC& desc)
{
   auto table = std::make_shared<Heap>(desc.NumDescriptors, device->GetDescriptorHandleIncrementSize(desc.Type));
   table->cpu_start = heap->GetCPUDescriptorHandleForHeapStart().ptr;
   if (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
      table->gpu_start = heap->GetGPUDescriptorHandleForHeapStart().ptr;
   if (!Hooks::Lifetime::SetState<HeapState>(heap, table))
      return;
   const uint64_t size = uint64_t(table->count) * table->increment;
   by_cpu.Add(table->cpu_start, table->cpu_start + size, table);
   if (table->gpu_start)
      by_gpu.Add(table->gpu_start, table->gpu_start + size, table);
}

// A game can't write a descriptor on two threads at once: Write and Copy, on the thread that does, are alone with it
void Write(D3D12_CPU_DESCRIPTOR_HANDLE destination, Descriptor descriptor)
{
   Heap* heap = by_cpu.Find(destination.ptr);
   if (!heap)
      return;
   descriptor.resource_id = GetResourceId(descriptor.resource);
   heap->descriptors.FindOrCreate(heap->GetIndex(destination.ptr)).StoreAlone(descriptor);
}

void Copy(D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source, uint32_t count)
{
   Heap* to = by_cpu.Find(destination.ptr);
   const Heap* from = by_cpu.Find(source.ptr);
   if (!to)
      return;
   const uint32_t to_index = to->GetIndex(destination.ptr);
   const uint32_t from_index = from ? from->GetIndex(source.ptr) : 0;
   count = std::min(count, to->count - to_index);
   const uint32_t readable = from ? std::min(count, from->count - from_index) : 0;
   // Backwards into the same heap's later descriptors, for ranges that overlap
   const bool backwards = from == to && to_index > from_index;
   for (uint32_t i = 0; i < count; i++)
   {
      const uint32_t offset = backwards ? count - 1 - i : i;
      const Descriptor copied = offset < readable ? from->descriptors.Load(from_index + offset) : Descriptor();
      if (copied.kind != Kind::None)
         to->descriptors.FindOrCreate(to_index + offset).StoreAlone(copied);
      else if (Seqlock<Descriptor>* overwritten = to->descriptors.Find(to_index + offset))
         overwritten->StoreAlone(copied);
   }
}

std::optional<Descriptor> Read(D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
   const Heap* heap = by_cpu.Find(handle.ptr);
   return heap ? std::optional(heap->descriptors.Load(heap->GetIndex(handle.ptr))) : std::nullopt;
}

std::optional<Descriptor> Read(D3D12_GPU_DESCRIPTOR_HANDLE table, uint32_t index)
{
   const Heap* heap = by_gpu.Find(table.ptr);
   if (!heap)
      return std::nullopt;
   const uint64_t first = (table.ptr - heap->gpu_start) / heap->increment;
   if (first + index >= heap->count)
      return std::nullopt;
   return heap->descriptors.Load(uint32_t(first + index));
}

Stats GetStats()
{
   Stats stats;
   by_cpu.ForEach([&](const Heap& heap) {
      stats.heaps++;
      stats.descriptors += heap.count;
   });
   std::shared_lock lock(resources_mutex);
   stats.resources = uint32_t(resources.size());
   stats.buffers = uint32_t(buffers.size());
   return stats;
}
} // namespace D3D12
} // namespace Descriptors
} // namespace Resources
} // namespace Luma
