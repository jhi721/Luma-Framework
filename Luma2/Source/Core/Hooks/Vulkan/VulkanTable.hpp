#pragma once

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
      std::unique_lock lock(mutex);
      Entry& entry = entries[ToId(handle)];
      entry.object = std::move(object);
      entry.count++;
   }

   // The object if this was its last handle
   template <typename Handle>
   std::shared_ptr<Object> Remove(Handle handle)
   {
      std::unique_lock lock(mutex);
      const auto it = entries.find(ToId(handle));
      if (it == entries.end() || --it->second.count > 0)
         return nullptr;
      std::shared_ptr<Object> object = std::move(it->second.object);
      entries.erase(it);
      return object;
   }

   template <typename Handle>
   std::shared_ptr<Object> Find(Handle handle) const
   {
      std::shared_lock lock(mutex);
      const auto it = entries.find(ToId(handle));
      return it != entries.end() ? it->second.object : nullptr;
   }

   std::vector<std::shared_ptr<Object>> GetAll() const
   {
      std::shared_lock lock(mutex);
      std::vector<std::shared_ptr<Object>> objects;
      objects.reserve(entries.size());
      for (const auto& [handle, entry] : entries)
         objects.push_back(entry.object);
      return objects;
   }

   template <typename Visit>
   void ForEach(Visit&& visit) const
   {
      std::shared_lock lock(mutex);
      for (const auto& [handle, entry] : entries)
         visit(*entry.object);
   }

   template <typename Predicate>
   void RemoveIf(Predicate&& predicate)
   {
      std::unique_lock lock(mutex);
      std::erase_if(entries, [&](const auto& entry) { return predicate(*entry.second.object); });
   }

private:
   struct Entry
   {
      std::shared_ptr<Object> object;
      uint32_t count = 0;
   };

   // Never held with another lock
   mutable std::shared_mutex mutex;
   std::unordered_map<uint64_t, Entry> entries;
};
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
