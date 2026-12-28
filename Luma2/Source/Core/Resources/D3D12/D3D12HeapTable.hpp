#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "Common/Seqlock.hpp"

namespace Luma {
namespace Resources {
// Of all tables: a version is never seen twice, whichever table it was
inline std::atomic<uint64_t> heap_table_version = 0;

// The game's descriptor heaps by the range of their handles. Heaps rarely come and go, while every thread looks handles up all the
// time: each reads a list of its own, without the lock. `Tag` tells tables of the same T apart.
template <typename T, typename Tag = void>
class HeapTable
{
public:
   void Add(uint64_t start, uint64_t end, std::shared_ptr<T> heap)
   {
      std::scoped_lock lock(mutex);
      ranges.insert(std::ranges::upper_bound(ranges, start, {}, &Range::start), Range{start, end, std::move(heap)});
      version.store(++heap_table_version, std::memory_order_release);
   }

   void Remove(const T* heap)
   {
      std::scoped_lock lock(mutex);
      std::erase_if(ranges, [heap](const Range& range) { return range.heap.get() == heap; });
      copy.reset(); // It would hold the heap until the next lookup
      version.store(++heap_table_version, std::memory_order_release);
   }

   // Alive until the calling thread looks for another one, also when another thread destroys the heap meanwhile
   T* Find(uint64_t handle) const
   {
      thread_local Seen seen;
      if (seen.version != 0 && seen.version == version.load(std::memory_order_acquire))
      {
         const Range* range = FindIn(*seen.ranges, handle);
         return range ? range->heap.get() : nullptr;
      }
      return FindLocked(seen, handle);
   }

   template <typename Function>
   void ForEach(Function&& function) const
   {
      std::scoped_lock lock(mutex);
      for (const Range& range : ranges)
         function(*range.heap);
   }

private:
   struct Range
   {
      uint64_t start = 0;
      uint64_t end = 0;
      std::shared_ptr<T> heap;
   };

   using Ranges = std::vector<Range>; // By start

   struct Seen
   {
      uint64_t version = 0; // Of `ranges`
      std::shared_ptr<const Ranges> ranges;
      uint64_t last_version = 0; // At the last lookup under the lock
      std::shared_ptr<T> last; // Found by it in the table's own list
   };

   // Apart from Find, which every thread runs all the time
   __declspec(noinline) T* FindLocked(Seen& seen, uint64_t handle) const
   {
      std::scoped_lock lock(mutex);
      const uint64_t current = version.load(std::memory_order_relaxed);
      const Range* range = FindIn(ranges, handle);
      seen.last = range ? range->heap : nullptr;
      // Copied once it stays the same between two lookups: a game that makes heaps by the thousand would copy the list for each
      if (std::exchange(seen.last_version, current) != current)
         return seen.last.get();
      if (!copy || copy_version != current)
      {
         copy = std::make_shared<const Ranges>(ranges);
         copy_version = current;
      }
      seen.version = current;
      seen.ranges = copy;
      return seen.last.get();
   }

   static const Range* FindIn(const Ranges& known, uint64_t handle)
   {
      const auto it = std::ranges::upper_bound(known, handle, {}, &Range::start);
      if (it == known.begin())
         return nullptr;
      const Range& range = *std::prev(it);
      return handle < range.end ? &range : nullptr;
   }

   mutable std::mutex mutex; // Taken last
   Ranges ranges;
   mutable std::shared_ptr<const Ranges> copy; // What the threads read
   mutable uint64_t copy_version = 0;
   std::atomic<uint64_t> version = 0;
};

// What Luma knows of each descriptor of a heap, allocated a chunk at a time as it's written: a large shader-visible heap is mostly
// never read. Threads write the same heap all the time, each its own descriptors: there's no lock to share.
template <typename T>
class DescriptorArray
{
public:
   explicit DescriptorArray(uint32_t count) : count(count), chunks((size_t(count) + CHUNK - 1) / CHUNK) {}

   ~DescriptorArray()
   {
      for (const std::atomic<Seqlock<T>*>& chunk : chunks)
         delete[] chunk.load(std::memory_order_relaxed);
   }

   DescriptorArray(const DescriptorArray&) = delete;
   DescriptorArray& operator=(const DescriptorArray&) = delete;

   // Null for one in a chunk never written
   Seqlock<T>* Find(uint32_t index) const
   {
      Seqlock<T>* chunk = chunks[index / CHUNK].load(std::memory_order_acquire);
      return chunk ? &chunk[index % CHUNK] : nullptr;
   }

   Seqlock<T>& FindOrCreate(uint32_t index)
   {
      std::atomic<Seqlock<T>*>& chunk = chunks[index / CHUNK];
      Seqlock<T>* values = chunk.load(std::memory_order_acquire);
      if (!values)
      {
         auto created = std::make_unique<Seqlock<T>[]>(std::min(CHUNK, count - index / CHUNK * CHUNK));
         if (chunk.compare_exchange_strong(values, created.get(), std::memory_order_acq_rel, std::memory_order_acquire))
            values = created.release();
      }
      return values[index % CHUNK];
   }

   T Load(uint32_t index) const
   {
      const Seqlock<T>* value = Find(index);
      return value ? value->Load() : T();
   }

   // `function(index, value)` for the chunks written
   template <typename Function>
   void ForEach(Function&& function) const
   {
      for (size_t i = 0; i < chunks.size(); i++)
      {
         const Seqlock<T>* chunk = chunks[i].load(std::memory_order_acquire);
         for (uint32_t index = uint32_t(i) * CHUNK; chunk && index < std::min<uint64_t>(count, (uint64_t(i) + 1) * CHUNK); index++)
            function(index, chunk[index % CHUNK].Load());
      }
   }

private:
   static constexpr uint32_t CHUNK = 1024;

   uint32_t count = 0;
   std::vector<std::atomic<Seqlock<T>*>> chunks;
};
} // namespace Resources
} // namespace Luma
