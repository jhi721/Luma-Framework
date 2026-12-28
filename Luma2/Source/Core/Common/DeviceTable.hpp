#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace Luma {
// Of all tables: a version is never seen twice, whichever table it was
inline std::atomic<uint64_t> device_table_version = 0;

// Thread-safe table keyed by normalized device pointer. Each T is heap-allocated, so T* stays valid until Erase or replacement.
// Never held with another lock.
template <typename T>
struct DeviceTable
{
   struct Entry
   {
      const void* key = nullptr;
      std::unique_ptr<T> value;
   };

   mutable std::shared_mutex mutex;
   std::vector<Entry> entries;
   std::atomic<uint64_t> version = ++device_table_version; // Changes with the entries

   // Asked at every draw by every recording thread: the last answer is kept, without the lock's shared cache line
   T* Find(const void* key) const
   {
      struct Last
      {
         const void* key = nullptr;
         T* value = nullptr;
         uint64_t version = 0;
      };

      if (!key)
         return nullptr;
      thread_local Last last;
      const uint64_t current = version.load(std::memory_order_acquire);
      if (last.version == current && last.key == key)
         return last.value;
      std::shared_lock lock(mutex);
      const auto it = std::ranges::find(entries, key, &Entry::key);
      last = {key, it != entries.end() ? it->value.get() : nullptr, version.load(std::memory_order_relaxed)};
      return last.value;
   }

   template <typename... Args>
   T* Emplace(const void* key, Args&&... args)
   {
      if (!key)
         return nullptr;
      auto created = std::make_unique<T>(std::forward<Args>(args)...);
      T* raw = created.get();
      std::unique_lock lock(mutex);
      const auto it = std::ranges::find(entries, key, &Entry::key);
      if (it != entries.end())
         it->value = std::move(created);
      else
         entries.push_back({key, std::move(created)});
      version.store(++device_table_version, std::memory_order_release);
      return raw;
   }

   template <typename... Args>
   T* FindOrCreate(const void* key, Args&&... args)
   {
      if (!key)
         return nullptr;
      if (T* found = Find(key))
         return found;
      std::unique_lock lock(mutex);
      const auto it = std::ranges::find(entries, key, &Entry::key);
      if (it != entries.end())
         return it->value.get();
      auto created = std::make_unique<T>(std::forward<Args>(args)...);
      T* raw = created.get();
      entries.push_back({key, std::move(created)});
      version.store(++device_table_version, std::memory_order_release);
      return raw;
   }

   void Erase(const void* key)
   {
      if (!key)
         return;
      std::unique_ptr<T> removed;
      {
         std::unique_lock lock(mutex);
         const auto it = std::ranges::find(entries, key, &Entry::key);
         if (it == entries.end())
            return;
         removed = std::move(it->value);
         entries.erase(it);
         version.store(++device_table_version, std::memory_order_release);
      }
      // Destroy outside the lock in case ~T touches other state
   }
};
} // namespace Luma
