#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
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

// The calling thread's own references to objects that many threads hold: copies of one count on a cache line that no other thread writes to. For a
// `thread_local`, whose memory is only taken once it's used. `Size` as LookupCache's: this many objects may outlive their last other owner until
// the thread needs their places or ends.
template <typename Object, size_t Size>
class OwnReferences
{
   static_assert((Size & (Size - 1)) == 0 && Size >= 4);

public:
   // Null when the thread has none. `object` is only compared, so it may be dead: one that is held here is alive, and no other can have its address.
   const std::shared_ptr<Object>* Find(const Object* object) const
   {
      if (!sets)
         return nullptr;
      const Set& set = (*sets)[GetIndex(object)];
      const auto held = std::ranges::find(set, object, &std::shared_ptr<Object>::get);
      return held != set.end() ? &*held : nullptr;
   }

   // Not null. Until the thread's next Keep.
   const std::shared_ptr<Object>& Keep(std::shared_ptr<Object> object)
   {
      if (!sets)
         sets = std::make_unique<std::array<Set, Size / 4>>();
      Object* const kept = object.get();
      Set& set = (*sets)[GetIndex(kept)];
      std::ranges::rotate(set, set.end() - 1); // The oldest one goes
      set[0] = std::shared_ptr<Object>(std::make_shared<std::shared_ptr<Object>>(std::move(object)), kept);
      return set[0];
   }

private:
   using Set = std::array<std::shared_ptr<Object>, 4>; // The objects of one index: a few that share it don't push each other out

   static size_t GetIndex(const Object* object) { return size_t(uint64_t(reinterpret_cast<uintptr_t>(object)) * 0x9E3779B97F4A7C15ull >> 32) & (Size / 4 - 1); }

   std::unique_ptr<std::array<Set, Size / 4>> sets;
};
} // namespace Luma
