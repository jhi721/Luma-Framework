#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace Luma {
// What the calling thread found in a map with a lock and a version that changes with the map, under the lock: finding it again takes no lock.
// For a `thread_local`. `Size`, a power of two: how many keys a thread goes through.
template <typename Value, size_t Size>
class LookupCache
{
   static_assert((Size & (Size - 1)) == 0);

public:
   // Null when the map has to be asked
   const Value* Find(uint64_t key, const std::atomic<uint64_t>& version) const
   {
      const Entry& entry = entries[GetIndex(key)];
      return entry.key == key && entry.version == version.load(std::memory_order_acquire) ? &entry.value : nullptr;
   }

   // With the map's lock held, what it has for the key now. Also that it has nothing.
   const Value& Keep(uint64_t key, const std::atomic<uint64_t>& version, Value value)
   {
      Entry& entry = entries[GetIndex(key)];
      entry = {key, version.load(std::memory_order_relaxed), std::move(value)};
      return entry.value;
   }

private:
   struct Entry
   {
      uint64_t key = 0;
      uint64_t version = 0; // None has this one: they start at 1
      Value value = {};
   };

   static size_t GetIndex(uint64_t key) { return size_t(key * 0x9E3779B97F4A7C15ull >> 32) & (Size - 1); }

   std::array<Entry, Size> entries;
};
} // namespace Luma
