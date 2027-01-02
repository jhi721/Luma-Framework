#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12MirrorsInternal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "Common/LookupCache.hpp"
#include "Common/Seqlock.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Resources/D3D12/D3D12HeapTable.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Trace/StateNames.hpp"
#include "Utils/Debug.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Resources {
namespace Mirrors {
namespace D3D12 {
namespace Internal {
// Luma's CPU heaps grow by this many descriptors
constexpr uint32_t POOL_CHUNK = 4096;

struct Pool
{
   std::vector<ComPtr<ID3D12DescriptorHeap>> heaps;
   std::vector<uint64_t> free;
   uint32_t used_in_last = POOL_CHUNK;
   uint32_t increment = 0;
};

struct Pools
{
   std::mutex mutex; // After handles_mutex
   std::array<Pool, D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES> pools;
   bool released = false;
};

Slot::~Slot()
{
   std::scoped_lock lock(pools->mutex);
   if (!pools->released)
      pools->pools[type].free.push_back(handle);
   if (sampler)
      sampler_count--;
   else if (counted)
      CountView(-1);
}
} // namespace Internal

namespace {
using Internal::InPlaceTarget;
using Internal::OwnedResource;
using Internal::Pool;
using Internal::POOL_CHUNK;
using Internal::Pools;
using Internal::ResourceMirrorState;
using Internal::Slot;

struct DescriptorPoolState
{
   std::shared_ptr<Pools> pools = std::make_shared<Pools>();
};

DescriptorPoolState* GetOrCreatePoolState(ID3D12Device* device)
{
   if (!device)
      return nullptr;
   return Hooks::Lifetime::GetOrCreateState<DescriptorPoolState>(device, [] { return new DescriptorPoolState(); });
}

std::array<std::atomic<uint32_t>, D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES> increments = {};

// Game CPU handles (not shader-visible) to the mirror's descriptor they stand for
std::shared_mutex handles_mutex; // Before pools->mutex and the heap table's
std::map<uint64_t, std::shared_ptr<Slot>> handles;
std::atomic<uint64_t> handles_version = 1; // Changes with `handles`, under the lock
std::unordered_map<uint64_t, std::vector<uint64_t>> game_handles; // By the mirror's descriptor: a copy shares the slot of its source

// Tracked CPU views of unmirrored 2D textures (only populated when Chains::IsNeeded()), for backfill on lazy mirror creation
struct TrackedUnmirroredView
{
   ViewKind kind = ViewKind::ShaderResource;
   ID3D12Resource* resource = nullptr;
   bool has_desc = false;

   union
   {
      D3D12_SHADER_RESOURCE_VIEW_DESC srv;
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
      D3D12_RENDER_TARGET_VIEW_DESC rtv;
      D3D12_DEPTH_STENCIL_VIEW_DESC dsv;
   } desc = {};
};

// The handles whose view is of a resource. Only the heap table's lock is taken while it's held.
struct ResourceViewShard
{
   std::mutex mutex;
   std::unordered_map<ID3D12Resource*, std::vector<uint64_t>> handles;
};

std::array<ResourceViewShard, 64> view_shards; // By the resource's address: threads creating views rarely meet

ResourceViewShard& GetViewShard(const ID3D12Resource* resource)
{
   return view_shards[(reinterpret_cast<uintptr_t>(resource) >> 8) % view_shards.size()];
}

// What the game put in a shader-visible sampler heap, which it may never write again: a change of the LOD bias has to rewrite it
struct BoundSamplers
{
   ID3D12Device* device = nullptr;
   uint64_t start = 0;
   uint32_t increment = 0;
   std::mutex mutex; // Before handles_mutex and the heap table's. Held while Luma writes the heap.
   std::vector<std::optional<D3D12_SAMPLER_DESC>> samplers; // The game's, of those that can have a mirror. Empty once the heap is gone.
   uint32_t generation = 0;
   bool swapping = false;

   D3D12_CPU_DESCRIPTOR_HANDLE GetHandle(size_t index) const { return {SIZE_T(start + index * increment)}; }
};

struct TrackedHeap
{
   uint64_t start = 0;
   uint32_t count = 0;
   uint32_t increment = 0;
   bool shader_visible = false; // Then it has neither of these
   std::vector<std::atomic<uint64_t>> slot_bits; // The descriptors in `handles`: most copies are of none
   DescriptorArray<TrackedUnmirroredView> views; // A null resource for none
   std::shared_ptr<BoundSamplers> bound_samplers; // Only with Samplers::Options::bias_only

   TrackedHeap(uint64_t start, uint32_t count, uint32_t increment, bool shader_visible)
       : start(start), count(count), increment(increment), shader_visible(shader_visible), slot_bits(shader_visible ? 0 : (size_t(count) + 63) / 64),
         views(shader_visible ? 0 : count)
   {
   }

   uint64_t GetEnd() const { return start + uint64_t(count) * increment; }

   uint64_t GetHandle(uint32_t index) const { return start + uint64_t(index) * increment; }

   uint32_t GetIndex(uint64_t handle) const { return uint32_t((handle - start) / increment); }

   void SetSlot(uint64_t handle, bool has_slot)
   {
      if (shader_visible)
         return;
      const uint32_t index = GetIndex(handle);
      const uint64_t bit = 1ull << (index % 64);
      if (has_slot)
         slot_bits[index / 64].fetch_or(bit, std::memory_order_relaxed);
      else
         slot_bits[index / 64].fetch_and(~bit, std::memory_order_relaxed);
   }

   // The next of [index, end) with a slot, `end` for none
   uint32_t FindNextSlot(uint32_t index, uint32_t end) const
   {
      while (!shader_visible && index < end)
      {
         const uint64_t bits = slot_bits[index / 64].load(std::memory_order_relaxed) >> (index % 64);
         if (bits)
            return std::min(end, index + uint32_t(std::countr_zero(bits)));
         index = (index / 64 + 1) * 64;
      }
      return end;
   }

   bool HasSlots(uint64_t handle, uint32_t size) const
   {
      const uint32_t index = GetIndex(handle);
      const uint32_t end = std::min(count, index + size);
      return FindNextSlot(index, end) != end;
   }
};

HeapTable<TrackedHeap> heaps;

// The heap when it has `views`: Luma saw it created, and it isn't shader-visible
TrackedHeap* FindViewHeap(uint64_t handle)
{
   TrackedHeap* heap = heaps.Find(handle);
   return heap && !heap->shader_visible ? heap : nullptr;
}

void RemoveResourceView(ID3D12Resource* resource, uint64_t handle)
{
   ResourceViewShard& shard = GetViewShard(resource);
   std::scoped_lock lock(shard.mutex);
   if (const auto it = shard.handles.find(resource); it != shard.handles.end())
      std::erase(it->second, handle);
}

struct UnmirroredViewCleanup
{
   static constexpr size_t CACHE_SIZE = 256;

   ID3D12Resource* resource = nullptr;

   ~UnmirroredViewCleanup()
   {
      if (!resource)
         return;
      // Until the end: a copy checks its source under the lock
      ResourceViewShard& shard = GetViewShard(resource);
      std::scoped_lock lock(shard.mutex);
      const auto it = shard.handles.find(resource);
      if (it == shard.handles.end())
         return;
      for (const uint64_t handle : it->second)
      {
         TrackedHeap* heap = FindViewHeap(handle);
         // Another resource's by now, when another thread overwrote the descriptor meanwhile
         if (Seqlock<TrackedUnmirroredView>* view = heap ? heap->views.Find(heap->GetIndex(handle)) : nullptr)
         {
            view->Update([this](TrackedUnmirroredView& stored) {
               if (stored.resource == resource)
                  stored = {};
            });
         }
      }
      shard.handles.erase(it);
   }
};

std::shared_mutex in_place_targets_mutex; // Never held with another
std::map<SIZE_T, InPlaceTarget> in_place_targets;
std::atomic<size_t> in_place_target_count = 0;
std::atomic<uint64_t> in_place_targets_version = 1;

// With in_place_targets_mutex, after a change
void PublishInPlaceTargets()
{
   in_place_target_count = in_place_targets.size();
   in_place_targets_version.fetch_add(1, std::memory_order_release);
}

void EraseInPlaceTargets(SIZE_T start, SIZE_T end)
{
   if (in_place_target_count.load(std::memory_order_relaxed) == 0)
      return;
   std::unique_lock lock(in_place_targets_mutex);
   in_place_targets.erase(in_place_targets.lower_bound(start), in_place_targets.lower_bound(end));
   PublishInPlaceTargets();
}

// With handles_mutex: `handles` changes through these alone. PublishHandles after the last one.
std::map<uint64_t, std::shared_ptr<Slot>>::iterator EraseEntry(std::map<uint64_t, std::shared_ptr<Slot>>::iterator entry)
{
   const auto same_slot = game_handles.find(entry->second->handle);
   std::erase(same_slot->second, entry->first);
   if (same_slot->second.empty())
      game_handles.erase(same_slot);
   if (TrackedHeap* heap = heaps.Find(entry->first))
      heap->SetSlot(entry->first, false);
   Internal::entry_count--;
   return handles.erase(entry);
}

void EraseEntries(uint64_t start, uint64_t end)
{
   for (auto it = handles.lower_bound(start); it != handles.end() && it->first < end;)
      it = EraseEntry(it);
}

void SetEntry(uint64_t handle, std::shared_ptr<Slot> slot)
{
   if (const auto it = handles.find(handle); it != handles.end())
      EraseEntry(it);
   game_handles[slot->handle].push_back(handle);
   handles.emplace(handle, std::move(slot));
   if (TrackedHeap* heap = heaps.Find(handle))
      heap->SetSlot(handle, true);
   Internal::entry_count++;
}

void PublishHandles()
{
   handles_version.fetch_add(1, std::memory_order_release);
}

struct HeapState
{
   std::shared_ptr<TrackedHeap> heap;

   ~HeapState()
   {
      heaps.Remove(heap.get());
      if (heap->bound_samplers)
      {
         std::scoped_lock lock(heap->bound_samplers->mutex);
         heap->bound_samplers->samplers.clear();
      }
      if (heap->shader_visible)
         return;
      {
         std::unique_lock lock(handles_mutex);
         EraseEntries(heap->start, heap->GetEnd());
         PublishHandles();
      }
      EraseInPlaceTargets(SIZE_T(heap->start), SIZE_T(heap->GetEnd()));
      heap->views.ForEach([this](uint32_t index, const TrackedUnmirroredView& view) {
         if (view.resource)
            RemoveResourceView(view.resource, heap->GetHandle(index));
      });
   }
};

bool IsShaderVisible(uint64_t handle)
{
   const TrackedHeap* heap = heaps.Find(handle);
   return heap && heap->shader_visible;
}

// Without the lock. True for a heap Luma didn't see created.
bool MayHaveSlots(const TrackedHeap* heap, uint64_t handle, uint32_t count)
{
   return !heap || heap->HasSlots(handle, count);
}

std::shared_ptr<Slot> Allocate(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
   DescriptorPoolState* state = GetOrCreatePoolState(device);
   if (!state)
      return nullptr;
   auto slot = std::make_shared<Slot>();
   slot->pools = state->pools;
   slot->type = type;
   slot->device = device;
   std::scoped_lock lock(state->pools->mutex);
   if (state->pools->released)
      return nullptr;
   Pool& pool = state->pools->pools[type];
   if (!pool.free.empty())
   {
      slot->handle = pool.free.back();
      pool.free.pop_back();
      return slot;
   }
   if (pool.used_in_last == POOL_CHUNK)
   {
      const D3D12_DESCRIPTOR_HEAP_DESC desc = {type, POOL_CHUNK, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
      ComPtr<ID3D12DescriptorHeap> heap;
      Hooks::Scope::Guard scope;
      if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap))))
         return nullptr;
      pool.heaps.push_back(std::move(heap));
      pool.used_in_last = 0;
      pool.increment = Internal::GetIncrement(device, type);
   }
   slot->handle = pool.heaps.back()->GetCPUDescriptorHandleForHeapStart().ptr + uint64_t(pool.used_in_last++) * pool.increment;
   return slot;
}

Upgrade::ViewKind ToUpgradeKind(ViewKind kind)
{
   switch (kind)
   {
   case ViewKind::RenderTarget: return Upgrade::ViewKind::RenderTarget;
   case ViewKind::UnorderedAccess: return Upgrade::ViewKind::UnorderedAccess;
   case ViewKind::DepthStencil: return Upgrade::ViewKind::DepthStencil;
   default: return Upgrade::ViewKind::ShaderResource;
   }
}

template <typename Desc>
Desc MapFormat(const void* desc, ViewKind kind, const ResourceMirrorState& state, DXGI_FORMAT& format)
{
   Desc mapped = *static_cast<const Desc*>(desc);
   const DXGI_FORMAT best = Upgrade::GetBestViewFormat(mapped.Format, ToUpgradeKind(kind), state.original_info.format, state.info.format);
   if (best != DXGI_FORMAT_UNKNOWN)
      mapped.Format = best;
   format = mapped.Format;
   return mapped;
}

DXGI_FORMAT WriteMirrorView(ID3D12Device* device, ID3D12Resource* mirror, ViewKind kind, const void* desc, const ResourceMirrorState& state, uint64_t handle)
{
   DXGI_FORMAT format = state.info.format;
   const D3D12_CPU_DESCRIPTOR_HANDLE destination = {SIZE_T(handle)};
   Hooks::Scope::Guard scope;
   switch (kind)
   {
   case ViewKind::ShaderResource:
   {
      const auto mapped = desc ? std::optional(MapFormat<D3D12_SHADER_RESOURCE_VIEW_DESC>(desc, kind, state, format)) : std::nullopt;
      device->CreateShaderResourceView(mirror, mapped ? &*mapped : nullptr, destination);
      break;
   }
   case ViewKind::UnorderedAccess:
   {
      const auto mapped = desc ? std::optional(MapFormat<D3D12_UNORDERED_ACCESS_VIEW_DESC>(desc, kind, state, format)) : std::nullopt;
      device->CreateUnorderedAccessView(mirror, nullptr, mapped ? &*mapped : nullptr, destination);
      break;
   }
   case ViewKind::RenderTarget:
   {
      const auto mapped = desc ? std::optional(MapFormat<D3D12_RENDER_TARGET_VIEW_DESC>(desc, kind, state, format)) : std::nullopt;
      device->CreateRenderTargetView(mirror, mapped ? &*mapped : nullptr, destination);
      break;
   }
   case ViewKind::DepthStencil:
   {
      const auto mapped = desc ? std::optional(MapFormat<D3D12_DEPTH_STENCIL_VIEW_DESC>(desc, kind, state, format)) : std::nullopt;
      device->CreateDepthStencilView(mirror, mapped ? &*mapped : nullptr, destination);
      break;
   }
   default: return DXGI_FORMAT_UNKNOWN;
   }
   return format;
}

D3D12_DESCRIPTOR_HEAP_TYPE GetHeapType(ViewKind kind)
{
   switch (kind)
   {
   case ViewKind::RenderTarget: return D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
   case ViewKind::DepthStencil: return D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
   default: return D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
   }
}

void RefreshSampler(Slot& slot)
{
   const uint32_t generation = Samplers::GetGeneration(slot.device);
   if (slot.generation == generation)
      return;
   slot.generation = generation;
   const D3D12_SAMPLER_DESC mirror = Samplers::GetMirrorDesc(slot.game_sampler, Samplers::GetLodBiasOffset(slot.device)).value_or(slot.game_sampler);
   Hooks::Scope::Guard scope;
   slot.device->CreateSampler(&mirror, {SIZE_T(slot.handle)});
}

void Forget(uint64_t handle)
{
   if (Internal::entry_count.load(std::memory_order_relaxed) == 0 || !MayHaveSlots(heaps.Find(handle), handle, 1))
      return;
   std::unique_lock lock(handles_mutex);
   if (const auto it = handles.find(handle); it != handles.end())
   {
      EraseEntry(it);
      PublishHandles();
   }
}

void Remember(uint64_t handle, std::shared_ptr<Slot> slot)
{
   std::unique_lock lock(handles_mutex);
   SetEntry(handle, std::move(slot));
   PublishHandles();
}

// `view`'s resource is null to forget the descriptor's
void SetUnmirroredView(TrackedHeap& heap, uint32_t index, const TrackedUnmirroredView& view)
{
   Seqlock<TrackedUnmirroredView>* stored = view.resource ? &heap.views.FindOrCreate(index) : heap.views.Find(index);
   if (!stored || (!view.resource && !stored->Load().resource))
      return;
   ID3D12Resource* previous = nullptr;
   stored->Update([&](TrackedUnmirroredView& value) {
      previous = value.resource;
      value = view;
   });
   if (previous == view.resource)
      return;
   const uint64_t handle = heap.GetHandle(index);
   if (previous)
      RemoveResourceView(previous, handle);
   if (!view.resource)
      return;
   ResourceViewShard& shard = GetViewShard(view.resource);
   std::scoped_lock lock(shard.mutex);
   shard.handles[view.resource].push_back(handle);
}

void ForgetUnmirroredView(uint64_t handle)
{
   if (!(Chains::IsNeeded() || Scaling::IsNeeded()))
      return;
   if (TrackedHeap* heap = FindViewHeap(handle))
      SetUnmirroredView(*heap, heap->GetIndex(handle), {});
}

TrackedUnmirroredView FindUnmirroredView(uint64_t handle)
{
   const TrackedHeap* heap = FindViewHeap(handle);
   return heap ? heap->views.Load(heap->GetIndex(handle)) : TrackedUnmirroredView();
}

void RememberUnmirroredView(uint64_t handle, ViewKind kind, ID3D12Resource* resource, const void* desc)
{
   if (!(Chains::IsNeeded() || Scaling::IsNeeded()))
      return;
   TrackedHeap* heap = FindViewHeap(handle);
   if (!heap)
      return;
   // What the handle had is overwritten either way
   if (!resource || kind == ViewKind::ConstantBuffer)
      return ForgetUnmirroredView(handle);
   // Only a 2D texture gets one
   const bool has_cleanup = Hooks::Lifetime::GetStateCached<UnmirroredViewCleanup>(resource) != nullptr;
   if (!has_cleanup && resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
      return ForgetUnmirroredView(handle);
   TrackedUnmirroredView entry = {.kind = kind, .resource = resource, .has_desc = desc != nullptr};
   if (desc)
   {
      switch (kind)
      {
      case ViewKind::ShaderResource: entry.desc.srv = *static_cast<const D3D12_SHADER_RESOURCE_VIEW_DESC*>(desc); break;
      case ViewKind::UnorderedAccess: entry.desc.uav = *static_cast<const D3D12_UNORDERED_ACCESS_VIEW_DESC*>(desc); break;
      case ViewKind::RenderTarget: entry.desc.rtv = *static_cast<const D3D12_RENDER_TARGET_VIEW_DESC*>(desc); break;
      case ViewKind::DepthStencil: entry.desc.dsv = *static_cast<const D3D12_DEPTH_STENCIL_VIEW_DESC*>(desc); break;
      default: break;
      }
   }
   if (!has_cleanup)
      Hooks::Lifetime::GetOrCreateState<UnmirroredViewCleanup>(resource, [resource] { return new UnmirroredViewCleanup{resource}; });
   SetUnmirroredView(*heap, heap->GetIndex(handle), entry);
}

// `source` is null for a descriptor without a view. When another thread releases its texture meanwhile, the copy is without one too.
void CopyUnmirroredView(TrackedHeap& heap, uint32_t index, const Seqlock<TrackedUnmirroredView>* source)
{
   ID3D12Resource* const resource = source ? source->Load().resource : nullptr;
   if (!resource)
      return SetUnmirroredView(heap, index, {});
   const uint64_t handle = heap.GetHandle(index);
   ID3D12Resource* previous = nullptr;
   bool is_alive = false;
   {
      ResourceViewShard& shard = GetViewShard(resource);
      std::scoped_lock lock(shard.mutex);
      if (const TrackedUnmirroredView view = source->Load(); view.resource == resource)
      {
         is_alive = true;
         heap.views.FindOrCreate(index).Update([&](TrackedUnmirroredView& value) {
            previous = value.resource;
            value = view;
         });
         if (previous != resource)
            shard.handles[resource].push_back(handle);
      }
   }
   if (!is_alive)
      SetUnmirroredView(heap, index, {});
   else if (previous && previous != resource)
      RemoveResourceView(previous, handle);
}

// The copies stand for the same textures: they follow their mirrors too
void CopyUnmirroredViews(D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source, UINT count, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
   if (!(Chains::IsNeeded() || Scaling::IsNeeded()) || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER || !count)
      return;
   TrackedHeap* to = FindViewHeap(destination.ptr);
   if (!to)
      return;
   const TrackedHeap* from = FindViewHeap(source.ptr);
   const uint32_t first_to = to->GetIndex(destination.ptr);
   const uint32_t first_from = from ? from->GetIndex(source.ptr) : 0;
   const uint32_t size = std::min({count, to->count - first_to, from ? from->count - first_from : count});
   for (uint32_t i = 0; i < size; i++)
   {
      // Backwards into the later descriptors, for ranges that overlap
      const uint32_t offset = destination.ptr > source.ptr ? size - 1 - i : i;
      CopyUnmirroredView(*to, first_to + offset, from ? from->views.Find(first_from + offset) : nullptr);
   }
}

// With its mutex
void WriteBoundSampler(const BoundSamplers& bound, size_t index, const D3D12_SAMPLER_DESC& game_sampler, bool swapping)
{
   const std::optional<D3D12_SAMPLER_DESC> mirror = swapping ? Samplers::GetMirrorDesc(game_sampler, Samplers::GetLodBiasOffset(bound.device)) : std::nullopt;
   Hooks::Scope::Guard scope;
   bound.device->CreateSampler(mirror ? &*mirror : &game_sampler, bound.GetHandle(index));
}

// After the game's copy. RefreshBoundSamplers may have written over it meanwhile, where there was a sampler before.
void CopyBoundSamplers(BoundSamplers& bound, D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source, UINT count, bool swapping)
{
   std::scoped_lock lock(bound.mutex);
   const size_t first = size_t((destination.ptr - bound.start) / bound.increment);
   for (size_t i = 0; i < count && first + i < bound.samplers.size(); i++)
   {
      std::optional<D3D12_SAMPLER_DESC>& sampler = bound.samplers[first + i];
      const D3D12_CPU_DESCRIPTOR_HANDLE from = {source.ptr + i * bound.increment};
      const bool had_sampler = sampler.has_value();
      const Slot* slot = Internal::FindSlot(from.ptr);
      sampler = slot ? std::optional(slot->game_sampler) : std::nullopt;
      if (sampler)
      {
         WriteBoundSampler(bound, first + i, *sampler, swapping);
         Internal::swapped_copies.Add();
      }
      else if (had_sampler)
      {
         Hooks::Scope::Guard scope;
         bound.device->CopyDescriptorsSimple(1, bound.GetHandle(first + i), from, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
      }
   }
}

void SwapCopiedDescriptors(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source, UINT count, D3D12_DESCRIPTOR_HEAP_TYPE type,
   bool swap_views, bool swap_samplers)
{
   if (Internal::entry_count.load(std::memory_order_relaxed) == 0 || !count)
      return;
   const uint64_t increment = Internal::GetIncrement(device, type);
   const uint64_t source_end = source.ptr + count * increment;
   const uint64_t destination_end = destination.ptr + count * increment;
   const TrackedHeap* from = heaps.Find(source.ptr);
   const TrackedHeap* to = heaps.Find(destination.ptr);
   const bool shader_visible = to && to->shader_visible;
   if (!MayHaveSlots(from, source.ptr, count) && (shader_visible || !MayHaveSlots(to, destination.ptr, count)))
      return;
   if (shader_visible)
   {
      Hooks::Scope::Guard scope;
      const uint32_t first = from ? from->GetIndex(source.ptr) : 0;
      const uint32_t size = from ? std::min(count, from->count - first) : count;
      const auto find_next = [&](uint32_t i) { return from ? from->FindNextSlot(first + i, first + size) - first : i; };
      for (uint32_t i = find_next(0); i < size; i = find_next(i + 1))
      {
         Slot* slot = Internal::FindSlot(source.ptr + i * increment);
         if (!slot || !(slot->sampler ? swap_samplers : swap_views))
            continue;
         if (slot->sampler)
            RefreshSampler(*slot);
         device->CopyDescriptorsSimple(1, {SIZE_T(destination.ptr + i * increment)}, {SIZE_T(slot->handle)}, type);
         Internal::swapped_copies.Add();
      }
      return;
   }
   thread_local std::vector<std::pair<uint64_t, std::shared_ptr<Slot>>> copied;
   copied.clear();
   {
      std::shared_lock lock(handles_mutex);
      for (auto it = handles.lower_bound(source.ptr); it != handles.end() && it->first < source_end; ++it)
         copied.emplace_back(destination.ptr + (it->first - source.ptr), it->second);
      if (copied.empty())
      {
         const auto first = handles.lower_bound(destination.ptr);
         if (first == handles.end() || first->first >= destination_end)
            return;
      }
   }
   std::unique_lock lock(handles_mutex);
   EraseEntries(destination.ptr, destination_end);
   for (auto& [handle, slot] : copied)
      SetEntry(handle, std::move(slot));
   PublishHandles();
   copied.clear();
}

void CopyInPlaceTargets(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source, UINT count, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
   if ((type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) || in_place_target_count.load(std::memory_order_relaxed) == 0 || !device)
      return;
   const uint64_t increment = Internal::GetIncrement(device, type);
   std::unique_lock lock(in_place_targets_mutex);
   for (UINT i = 0; i < count; i++)
   {
      const SIZE_T to = SIZE_T(destination.ptr + i * increment);
      if (const auto it = in_place_targets.find(SIZE_T(source.ptr + i * increment)); it != in_place_targets.end())
         in_place_targets[to] = it->second;
      else
         in_place_targets.erase(to);
   }
   PublishInPlaceTargets();
}
} // namespace

namespace Internal {
uint32_t GetIncrement(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
   if (uint32_t cached = increments[type].load(std::memory_order_relaxed))
      return cached;
   const uint32_t size = device->GetDescriptorHandleIncrementSize(type);
   increments[type].store(size, std::memory_order_relaxed);
   return size;
}

uint32_t GetCachedIncrement(D3D12_DESCRIPTOR_HEAP_TYPE type)
{
   return increments[type].load(std::memory_order_relaxed);
}

Slot* FindSlot(uint64_t handle)
{
   if (entry_count.load(std::memory_order_relaxed) == 0)
      return nullptr;
   // It holds the slots, so that finding one again counts no references
   thread_local LookupCache<std::shared_ptr<Slot>, 64> cache;
   if (const std::shared_ptr<Slot>* known = cache.Find(handle, handles_version))
      return known->get();
   if (!MayHaveSlots(heaps.Find(handle), handle, 1))
      return nullptr;
   std::shared_lock lock(handles_mutex);
   const auto it = handles.find(handle);
   return cache.Keep(handle, handles_version, it != handles.end() ? it->second : nullptr).get();
}

void ReleaseDescriptorPools(ID3D12Device* device)
{
   if (DescriptorPoolState* state = Hooks::Lifetime::GetState<DescriptorPoolState>(device))
   {
      std::scoped_lock lock(state->pools->mutex);
      state->pools->released = true;
      for (Pool& pool : state->pools->pools)
      {
         pool.heaps.clear();
         pool.free.clear();
      }
   }
}

void EraseDescriptorHandlesForOriginal(ID3D12Resource* original)
{
   std::unique_lock lock(handles_mutex);
   for (auto it = handles.begin(); it != handles.end();)
   {
      if (it->second && it->second->original_resource == original)
         it = EraseEntry(it);
      else
         ++it;
   }
   PublishHandles();
}

void BackfillMirrorViews(ID3D12Device* device, ID3D12Resource* resource, const ResourceMirrorState& state)
{
   std::vector<uint64_t> view_handles;
   {
      ResourceViewShard& shard = GetViewShard(resource);
      std::scoped_lock lock(shard.mutex);
      if (const auto it = shard.handles.find(resource); it != shard.handles.end())
         view_handles = it->second;
   }
   for (const uint64_t handle : view_handles)
   {
      const TrackedUnmirroredView view = FindUnmirroredView(handle);
      // Overwritten meanwhile
      if (view.resource != resource)
         continue;
      std::shared_ptr<Slot> slot = Allocate(device, GetHeapType(view.kind));
      if (!slot)
         continue;
      const void* desc = view.has_desc ? static_cast<const void*>(&view.desc) : nullptr;
      slot->format = WriteMirrorView(device, state.mirror.Get(), view.kind, desc, state, slot->handle);
      slot->counted = true;
      slot->original_resource = resource;
      CountView(1);
      Remember(handle, std::move(slot));
   }
}

ID3D12Resource* FindUnmirroredViewResource(uint64_t handle)
{
   return FindUnmirroredView(handle).resource;
}

uint32_t FindTargetLevel(uint64_t handle)
{
   const TrackedUnmirroredView view = FindUnmirroredView(handle);
   if (!view.resource || !view.has_desc)
      return 0;
   if (view.kind == ViewKind::RenderTarget)
   {
      return view.desc.rtv.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D    ? view.desc.rtv.Texture2D.MipSlice
         : view.desc.rtv.ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY ? view.desc.rtv.Texture2DArray.MipSlice
                                                                             : 0;
   }
   if (view.kind == ViewKind::DepthStencil)
   {
      return view.desc.dsv.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D    ? view.desc.dsv.Texture2D.MipSlice
         : view.desc.dsv.ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY ? view.desc.dsv.Texture2DArray.MipSlice
                                                                             : 0;
   }
   return 0;
}

std::optional<InPlaceTarget> FindInPlaceTarget(SIZE_T handle)
{
   if (in_place_target_count.load(std::memory_order_relaxed) == 0)
      return std::nullopt;
   thread_local LookupCache<std::optional<InPlaceTarget>, 16> cache;
   if (const std::optional<InPlaceTarget>* known = cache.Find(handle, in_place_targets_version))
      return *known;
   std::shared_lock lock(in_place_targets_mutex);
   const auto it = in_place_targets.find(handle);
   return cache.Keep(handle, in_place_targets_version, it != in_place_targets.end() ? std::optional(it->second) : std::nullopt);
}

bool HasInPlaceTargets()
{
   return in_place_target_count.load(std::memory_order_relaxed) != 0;
}
} // namespace Internal

D3D12_CPU_DESCRIPTOR_HANDLE FindMirrorHandle(D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
   if (!handle.ptr)
      return {0};
   if (const Slot* slot = Internal::FindSlot(handle.ptr); slot && !slot->sampler)
      return {SIZE_T(slot->handle)};
   return {0};
}

D3D12_CPU_DESCRIPTOR_HANDLE FindOriginalHandle(D3D12_CPU_DESCRIPTOR_HANDLE mirror_handle)
{
   if (!mirror_handle.ptr || Internal::entry_count.load(std::memory_order_relaxed) == 0)
      return {0};
   std::shared_lock lock(handles_mutex);
   const auto it = game_handles.find(mirror_handle.ptr);
   return it != game_handles.end() ? D3D12_CPU_DESCRIPTOR_HANDLE{SIZE_T(it->second.front())} : D3D12_CPU_DESCRIPTOR_HANDLE{0};
}

ID3D12Resource* GetDescriptorResource(D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
   if (!handle.ptr)
      return nullptr;
   if (Internal::entry_count.load(std::memory_order_relaxed) != 0)
   {
      std::shared_lock lock(handles_mutex);
      if (const auto it = handles.find(handle.ptr); it != handles.end() && it->second && !it->second->sampler)
         return it->second->original_resource;
      if (const auto same_slot = game_handles.find(handle.ptr); same_slot != game_handles.end())
      {
         if (const auto it = handles.find(same_slot->second.front()); it != handles.end() && it->second && !it->second->sampler)
            return FindMirror(it->second->original_resource);
      }
   }
   if (ID3D12Resource* resource = Internal::FindUnmirroredViewResource(handle.ptr))
      return resource;
   if (const std::optional<Descriptors::D3D12::Descriptor> desc = Descriptors::D3D12::Read(handle))
      return desc->resource;
   return nullptr;
}

std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> GetResourceDescriptors(ID3D12Resource* resource)
{
   std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> result;
   if (!resource)
      return result;
   ID3D12Resource* original = FindOriginal(resource);
   const bool query_mirror = original != nullptr;
   ID3D12Resource* match_original = query_mirror ? original : resource;
   if (Internal::entry_count.load(std::memory_order_relaxed) != 0)
   {
      std::shared_lock lock(handles_mutex);
      for (const auto& [game_handle, slot] : handles)
      {
         if (!slot || slot->sampler || slot->original_resource != match_original)
            continue;
         result.push_back({SIZE_T(query_mirror ? slot->handle : game_handle)});
      }
   }
   if (!query_mirror)
   {
      ResourceViewShard& shard = GetViewShard(resource);
      std::scoped_lock lock(shard.mutex);
      if (const auto it = shard.handles.find(resource); it != shard.handles.end())
      {
         for (uint64_t h : it->second)
         {
            const D3D12_CPU_DESCRIPTOR_HANDLE handle = {SIZE_T(h)};
            if (std::ranges::none_of(result, [handle](const D3D12_CPU_DESCRIPTOR_HANDLE& existing) { return existing.ptr == handle.ptr; }))
               result.push_back(handle);
         }
      }
   }
   return result;
}

void TrackHeap(ID3D12Device* device, ID3D12DescriptorHeap* heap, const D3D12_DESCRIPTOR_HEAP_DESC& desc)
{
   auto tracked = std::make_shared<TrackedHeap>(heap->GetCPUDescriptorHandleForHeapStart().ptr, desc.NumDescriptors, Internal::GetIncrement(device, desc.Type),
      (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0);
   if (tracked->shader_visible && desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && Samplers::GetOptions().bias_only)
   {
      tracked->bound_samplers = std::make_shared<BoundSamplers>();
      tracked->bound_samplers->device = device;
      tracked->bound_samplers->start = tracked->start;
      tracked->bound_samplers->increment = tracked->increment;
      tracked->bound_samplers->samplers.resize(desc.NumDescriptors);
   }
   if (Hooks::Lifetime::SetState<HeapState>(heap, tracked))
      heaps.Add(tracked->start, tracked->GetEnd(), tracked);
}

void TrackView(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, ViewKind kind, ID3D12Resource* resource, const void* desc, bool swapping)
{
   const ResourceMirrorState* state = kind != ViewKind::ConstantBuffer ? FindMirrorState<OwnedResource>(resource) : nullptr;
   if (!state)
   {
      Forget(destination.ptr);
      if (resource && kind != ViewKind::ConstantBuffer)
         RememberUnmirroredView(destination.ptr, kind, resource, desc);
      else
         ForgetUnmirroredView(destination.ptr);
      return;
   }
   if (Chains::IsNeeded() || Scaling::IsNeeded())
      RememberUnmirroredView(destination.ptr, kind, resource, desc);
   else
      ForgetUnmirroredView(destination.ptr);
   if (IsShaderVisible(destination.ptr))
   {
      if (swapping)
      {
         WriteMirrorView(device, state->mirror.Get(), kind, desc, *state, destination.ptr);
         if (Internal::direct_writes++ == 0)
            ASSERT_ONCE_MSG(false, "A view of a mirrored texture was written straight into a shader-visible heap: it won't follow a toggle");
      }
      return;
   }
   std::shared_ptr<Slot> slot = Allocate(device, GetHeapType(kind));
   if (!slot)
      return Forget(destination.ptr);
   slot->format = WriteMirrorView(device, state->mirror.Get(), kind, desc, *state, slot->handle);
   slot->counted = true;
   slot->original_resource = resource;
   CountView(1);
   Remember(destination.ptr, std::move(slot));
}

#if DEVELOPMENT
namespace {
// Each kind once. What a shader reads is in the trace, without the anisotropy and LOD limits.
void LogSampler(const D3D12_SAMPLER_DESC& desc, bool is_shader_visible)
{
   static std::mutex mutex;
   static std::set<std::string> logged;
   const std::string text = std::format("{}, {} {} {}, anisotropy {}, LOD bias {}, LOD {} to {}, into a {} heap", Trace::StateNames::GetFilterName(uint32_t(desc.Filter)),
      Trace::StateNames::GetAddressName(uint32_t(desc.AddressU)), Trace::StateNames::GetAddressName(uint32_t(desc.AddressV)),
      Trace::StateNames::GetAddressName(uint32_t(desc.AddressW)), desc.MaxAnisotropy, desc.MipLODBias, desc.MinLOD, desc.MaxLOD, is_shader_visible ? "shader-visible" : "CPU");
   std::scoped_lock lock(mutex);
   if (logged.insert(text).second)
      Log::Info("D3D12: the game made a sampler: {}", text);
}
} // namespace
#endif

void TrackSampler(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, const D3D12_SAMPLER_DESC& desc, bool swapping)
{
   const bool is_shader_visible = IsShaderVisible(destination.ptr);
#if DEVELOPMENT
   LogSampler(desc, is_shader_visible);
#endif
   if (const TrackedHeap* heap = heaps.Find(destination.ptr); heap && heap->bound_samplers)
   {
      const std::shared_ptr<BoundSamplers> bound = heap->bound_samplers;
      std::scoped_lock lock(bound->mutex);
      const size_t index = size_t((destination.ptr - bound->start) / bound->increment);
      if (index >= bound->samplers.size())
         return;
      const bool had_sampler = bound->samplers[index].has_value();
      const bool can_have_mirror = Samplers::CanHaveMirror(desc);
      bound->samplers[index] = can_have_mirror ? std::optional(desc) : std::nullopt;
      if (can_have_mirror || had_sampler)
      {
         WriteBoundSampler(*bound, index, desc, swapping);
         Internal::direct_writes++;
      }
      return;
   }
   if (!Samplers::CanHaveMirror(desc))
      return Forget(destination.ptr);
   const std::optional<D3D12_SAMPLER_DESC> mirror = Samplers::GetMirrorDesc(desc, Samplers::GetLodBiasOffset(device));
   if (is_shader_visible)
   {
      if (swapping && mirror)
      {
         Hooks::Scope::Guard scope;
         device->CreateSampler(&*mirror, destination);
         Internal::direct_writes++;
      }
      return;
   }
   std::shared_ptr<Slot> slot = Allocate(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
   if (!slot)
      return Forget(destination.ptr);
   slot->sampler = true;
   slot->game_sampler = desc;
   slot->generation = Samplers::GetGeneration(device);
   Internal::sampler_count++;
   {
      // The game's while there's no mirror: a later offset changes it
      const D3D12_SAMPLER_DESC slot_desc = mirror.value_or(desc);
      Hooks::Scope::Guard scope;
      device->CreateSampler(&slot_desc, {SIZE_T(slot->handle)});
   }
   Remember(destination.ptr, std::move(slot));
}

DXGI_FORMAT PrepareView(ID3D12Device*, D3D12_CPU_DESCRIPTOR_HANDLE destination, ViewKind kind, ID3D12Resource* resource, DXGI_FORMAT game_format, bool has_desc)
{
   const InPlaceState* state = FindInPlace(resource);
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   if (state && has_desc)
   {
      const DXGI_FORMAT mapped = Upgrade::GetBestViewFormat(game_format, ToUpgradeKind(kind), state->original_info.format, state->info.format);
      if (mapped != DXGI_FORMAT_UNKNOWN && mapped != game_format)
         format = mapped;
   }
   if ((kind == ViewKind::RenderTarget || kind == ViewKind::DepthStencil) && destination.ptr)
   {
      if (state)
      {
         const DXGI_FORMAT bound = format != DXGI_FORMAT_UNKNOWN ? format : (has_desc && game_format != DXGI_FORMAT_UNKNOWN) ? game_format
                                                                                                                             : state->info.format;
         std::unique_lock lock(in_place_targets_mutex);
         in_place_targets[destination.ptr] = {bound, GetInPlaceScale(state)};
         PublishInPlaceTargets();
      }
      else if (Internal::FindInPlaceTarget(destination.ptr))
      {
         std::unique_lock lock(in_place_targets_mutex);
         in_place_targets.erase(destination.ptr);
         PublishInPlaceTargets();
      }
   }
   return format;
}

void TrackCopiedDescriptors(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source, UINT count, D3D12_DESCRIPTOR_HEAP_TYPE type,
   bool swap_views, bool swap_samplers)
{
   if (const TrackedHeap* heap = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? heaps.Find(destination.ptr) : nullptr; heap && heap->bound_samplers)
   {
      const std::shared_ptr<BoundSamplers> bound = heap->bound_samplers;
      return CopyBoundSamplers(*bound, destination, source, count, swap_samplers);
   }
   CopyUnmirroredViews(destination, source, count, type);
   SwapCopiedDescriptors(device, destination, source, count, type, swap_views, swap_samplers);
   CopyInPlaceTargets(device, destination, source, count, type);
}

void RefreshBoundSamplers()
{
   if (!Samplers::GetOptions().bias_only)
      return;
   std::vector<std::shared_ptr<BoundSamplers>> bounds;
   const bool swapping = Samplers::IsSwapping();
   heaps.ForEach([&](const TrackedHeap& heap) {
      if (heap.bound_samplers)
         bounds.push_back(heap.bound_samplers);
   });
   for (const std::shared_ptr<BoundSamplers>& bound : bounds)
   {
      std::scoped_lock lock(bound->mutex);
      if (bound->samplers.empty())
         continue;
      const uint32_t generation = Samplers::GetGeneration(bound->device);
      if (bound->generation == generation && bound->swapping == swapping)
         continue;
      bound->generation = generation;
      bound->swapping = swapping;
      // The GPU may be reading them, which D3D12 doesn't allow. Only the LOD bias differs, so that a frame in flight gets the old one or the new one:
      // the alternative is to stop every queue at each step of a slider.
      for (size_t i = 0; i < bound->samplers.size(); i++)
      {
         if (!bound->samplers[i])
            continue;
         WriteBoundSampler(*bound, i, *bound->samplers[i], swapping);
         Internal::swapped_copies.Add();
      }
   }
}
} // namespace D3D12
} // namespace Mirrors
} // namespace Resources
} // namespace Luma
