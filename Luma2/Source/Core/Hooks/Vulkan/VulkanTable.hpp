#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Common/LookupCache.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
// Handles are pointers on x64 and 64 bit numbers on x86
template <typename Handle>
uint64_t ToId(Handle handle)
{
   return (uint64_t)handle;
}

// Objects by handle. A driver may give two objects created alike the same handle: it's then destroyed as many times.
// `CacheSize`, a power of two: how many handles a thread goes through again and again (Get, Share).
template <typename Object, size_t CacheSize = 64>
class Table
{
   static_assert((CacheSize & (CacheSize - 1)) == 0);

public:
   // The one that had the handle until now, null if there was none
   template <typename Handle>
   std::shared_ptr<Object> Add(Handle handle, std::shared_ptr<Object> object)
   {
      Part& part = GetPart(ToId(handle));
      std::unique_lock lock(part.mutex);
      Entry& entry = part.entries[ToId(handle)];
      const uint64_t version = part.version.fetch_add(1, std::memory_order_release) + 1;
      if (entry.count++ == 0)
         entry.version = version;
      entry.object.swap(object); // The last one is released without the lock
      return object;
   }

   // For objects found with Get. The first with the handle stays, as a thread may be using it: the others are alike.
   template <typename Handle>
   void AddAlike(Handle handle, std::shared_ptr<Object> object)
   {
      Part& part = GetPart(ToId(handle));
      std::unique_lock lock(part.mutex);
      Entry& entry = part.entries[ToId(handle)];
      if (entry.count++ > 0)
         return;
      entry.version = part.version.fetch_add(1, std::memory_order_release) + 1;
      entry.object = std::move(object);
   }

   // For handles only one object can have. What was left there is dropped.
   template <typename Handle>
   void Replace(Handle handle, std::shared_ptr<Object> object)
   {
      Part& part = GetPart(ToId(handle));
      std::unique_lock lock(part.mutex);
      Entry& entry = part.entries[ToId(handle)];
      entry.count = 1;
      entry.version = part.version.fetch_add(1, std::memory_order_release) + 1;
      entry.object.swap(object);
   }

   // The object if this was its last handle
   template <typename Handle>
   std::shared_ptr<Object> Remove(Handle handle)
   {
      Part& part = GetPart(ToId(handle));
      std::unique_lock lock(part.mutex);
      const auto it = part.entries.find(ToId(handle));
      if (it == part.entries.end() || --it->second.count > 0)
         return nullptr;
      std::shared_ptr<Object> object = std::move(it->second.object);
      part.entries.erase(it);
      part.version.fetch_add(1, std::memory_order_release);
      return object;
   }

   // Unless the handle is another object's by now
   template <typename Handle>
   void Remove(Handle handle, const Object* object)
   {
      std::shared_ptr<Object> removed;
      Part& part = GetPart(ToId(handle));
      std::unique_lock lock(part.mutex);
      const auto it = part.entries.find(ToId(handle));
      if (it == part.entries.end() || it->second.object.get() != object)
         return;
      removed = std::move(it->second.object);
      part.entries.erase(it);
      part.version.fetch_add(1, std::memory_order_release);
   }

   template <typename Handle>
   std::shared_ptr<Object> Find(Handle handle) const
   {
      return Find(handle, UINT64_MAX);
   }

   // Without a lock or a reference, which all the threads would write to, once this thread has looked the handle up. Only for objects added
   // with AddAlike or Replace, by a handle the game passed to the current call and may not destroy meanwhile.
   template <typename Handle>
   Object* Get(Handle handle) const
   {
      const uint64_t id = ToId(handle);
      Cached& cached = GetCached(id);
      const uint64_t version = GetPart(id).version.load(std::memory_order_acquire);
      if (cached.version != version || cached.id != id || cached.table != table_id)
         cached = {table_id, id, version, Find(handle).get()};
      return cached.object;
   }

   // As Find, for objects that a thread looks up again and again to hold them: copies count on this thread's own cache line, and only what it
   // doesn't have yet takes the lock. The handle is as Get's, the object may be any. Until the thread's next Share.
   template <typename Handle>
   const std::shared_ptr<Object>& Share(Handle handle) const
   {
      thread_local OwnReferences<Object, CacheSize> references;
      static const std::shared_ptr<Object> none;
      const Object* const object = Get(handle); // Not read here: another thread may have replaced it
      if (!object)
         return none;
      if (const std::shared_ptr<Object>* const held = references.Find(object))
         return *held;
      std::shared_ptr<Object> found = Find(handle);
      return found ? references.Keep(std::move(found)) : none;
   }

   // For this thread's next Get, by a caller that knows that the table has `object` with the handle
   template <typename Handle>
   void Remember(Handle handle, Object* object) const
   {
      const uint64_t id = ToId(handle);
      GetCached(id) = {table_id, id, GetPart(id).version.load(std::memory_order_acquire), object};
   }

   // To find the handle's object later, when the handle may already be another one's
   template <typename Handle>
   uint64_t GetVersion(Handle handle) const
   {
      return GetPart(ToId(handle)).version.load(std::memory_order_relaxed);
   }

   // Null when it was destroyed since `version`
   template <typename Handle>
   std::shared_ptr<Object> Find(Handle handle, uint64_t version) const
   {
      const Part& part = GetPart(ToId(handle));
      std::shared_lock lock(part.mutex);
      const auto it = part.entries.find(ToId(handle));
      return it != part.entries.end() && it->second.version <= version ? it->second.object : nullptr;
   }

   std::vector<std::shared_ptr<Object>> GetAll() const
   {
      std::vector<std::shared_ptr<Object>> objects;
      for (const Part& part : parts)
      {
         std::shared_lock lock(part.mutex);
         objects.reserve(objects.size() + part.entries.size());
         for (const auto& [handle, entry] : part.entries)
            objects.push_back(entry.object);
      }
      return objects;
   }

   template <typename Visit>
   void ForEach(Visit&& visit) const
   {
      for (const Part& part : parts)
      {
         std::shared_lock lock(part.mutex);
         for (const auto& [handle, entry] : part.entries)
            visit(*entry.object);
      }
   }

   template <typename Predicate>
   void RemoveIf(Predicate&& predicate)
   {
      for (Part& part : parts)
      {
         std::unique_lock lock(part.mutex);
         if (std::erase_if(part.entries, [&](const auto& entry) { return predicate(*entry.second.object); }) > 0)
            part.version.fetch_add(1, std::memory_order_release);
      }
   }

   // Unique, also among the destroyed tables
   uint64_t GetId() const { return table_id; }

   // In 32 bits, as x86 has no multiplication of 64
   static uint32_t Mix(uint64_t id)
   {
      uint32_t mixed = uint32_t(id) ^ (uint32_t(id >> 32) * 0x85EBCA6Bu);
      mixed = (mixed ^ (mixed >> 15)) * 0x9E3779B1u;
      return mixed ^ (mixed >> 16);
   }

private:
   static constexpr size_t PART_BITS = 4;
   static constexpr size_t CACHE_LINE = 64;

   struct Entry
   {
      std::shared_ptr<Object> object;
      uint32_t count = 0;
      uint64_t version = 0; // Part::version once it was added
   };

   // Handles are aligned pointers or small numbers
   struct Hash
   {
      size_t operator()(uint64_t id) const { return size_t(Mix(id)); }
   };

   // Of the handles: threads with different ones don't wait for each other
   struct Part
   {
      // No other lock is taken while it's held
      alignas(CACHE_LINE) mutable std::shared_mutex mutex;
      std::unordered_map<uint64_t, Entry, Hash> entries;
      // Counts the changes. On a line of its own: it's read far more often.
      alignas(CACHE_LINE) std::atomic<uint64_t> version = 0;
   };

   // What this thread looked up last with Get
   struct Cached
   {
      uint64_t table = 0;
      uint64_t id = 0;
      uint64_t version = 0;
      Object* object = nullptr;
   };

   // The handle's, or the one to replace
   Cached& GetCached(uint64_t id) const
   {
      if constexpr (CacheSize <= 64)
      {
         thread_local std::array<Cached, CacheSize> cache;
         return cache[Mix(id) % cache.size()];
      }
      else
      {
         // Only the threads that use a large one have it, and a few handles with one index don't push each other out
         using Set = std::array<Cached, 4>;
         thread_local std::unique_ptr<std::array<Set, CacheSize / 4>> cache;
         if (!cache)
            cache = std::make_unique<std::array<Set, CacheSize / 4>>();
         Set& set = (*cache)[Mix(id) % cache->size()];
         const auto cached = std::ranges::find_if(set, [&](const Cached& entry) { return entry.id == id && entry.table == table_id; });
         if (cached != set.end())
            return *cached;
         std::ranges::rotate(set, set.end() - 1); // The oldest one goes
         return set[0];
      }
   }

   const Part& GetPart(uint64_t id) const { return parts[Mix(id) >> (32 - PART_BITS)]; }

   Part& GetPart(uint64_t id) { return parts[Mix(id) >> (32 - PART_BITS)]; }

   static inline std::atomic<uint64_t> last_table_id = 0;

   const uint64_t table_id = ++last_table_id; // Another table can have the address later
   std::array<Part, size_t(1) << PART_BITS> parts;
};
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
