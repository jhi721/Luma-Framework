#pragma once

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
template <typename Object>
class Table
{
public:
   template <typename Handle>
   void Add(Handle handle, std::shared_ptr<Object> object)
   {
      Part& part = GetPart(ToId(handle));
      std::unique_lock lock(part.mutex);
      Entry& entry = part.entries[ToId(handle)];
      const uint64_t version = part.version.fetch_add(1, std::memory_order_release) + 1;
      if (entry.count++ == 0)
         entry.version = version;
      entry.object.swap(object); // The last one is released without the lock
   }

   // For objects found with Get. The first one with the handle stays, as a thread may be using it: the others are alike.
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

   // Without a lock or a reference, which all the threads would write to, once this thread has looked the handle up. Only for handles that the game
   // passed to the current call and may not destroy meanwhile, of the few objects that all the threads share. They are added with AddAlike.
   template <typename Handle>
   const Object* Get(Handle handle) const
   {
      struct Cached
      {
         uint64_t table = 0;
         uint64_t id = 0;
         uint64_t version = 0;
         const Object* object = nullptr;
      };

      thread_local std::array<Cached, 64> cache;
      const uint64_t id = ToId(handle);
      Cached& cached = cache[Mix(id) % cache.size()];
      const uint64_t version = GetPart(id).version.load(std::memory_order_acquire);
      if (cached.table != table_id || cached.id != id || cached.version != version)
         cached = {table_id, id, version, Find(handle).get()};
      return cached.object;
   }

   // To find the handle's current object later, when the handle may already be another one's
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

   static uint64_t Mix(uint64_t id)
   {
      id *= HASH_MULTIPLIER;
      return id ^ (id >> 32);
   }

private:
   static constexpr uint64_t HASH_MULTIPLIER = 0x9E3779B97F4A7C15ull;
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

   // Of the handles, so that threads with different ones don't wait for each other
   struct Part
   {
      // No other lock is taken while it's held
      alignas(CACHE_LINE) mutable std::shared_mutex mutex;
      std::unordered_map<uint64_t, Entry, Hash> entries;
      alignas(CACHE_LINE) std::atomic<uint64_t> version = 0; // Counts the changes. On a line of its own: it's read far more often.
   };

   const Part& GetPart(uint64_t id) const { return parts[(id * HASH_MULTIPLIER) >> (64 - PART_BITS)]; }

   Part& GetPart(uint64_t id) { return parts[(id * HASH_MULTIPLIER) >> (64 - PART_BITS)]; }

   static inline std::atomic<uint64_t> last_table_id = 0;

   const uint64_t table_id = ++last_table_id; // Another table can have the address later
   std::array<Part, size_t(1) << PART_BITS> parts;
};
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
