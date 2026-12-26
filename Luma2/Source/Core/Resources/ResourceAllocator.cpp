#include "Resources/ResourceAllocator.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace Luma {
namespace Resources {
namespace Allocator {
namespace {
std::mutex textures_mutex; // The innermost
std::unordered_map<const void*, TextureInfo> textures; // By holder
} // namespace

namespace Internal {
Counters counters;

void CountTransient(int64_t count, uint64_t bytes)
{
   counters.transient_textures += count;
   counters.transient_bytes += count * int64_t(bytes);
}

void AddTexture(const void* holder, TextureInfo info)
{
   counters.textures.fetch_add(1, std::memory_order_relaxed);
   counters.bytes.fetch_add(int64_t(info.bytes), std::memory_order_relaxed);
   counters.created.fetch_add(1, std::memory_order_relaxed);
   std::scoped_lock lock(textures_mutex);
   textures.insert_or_assign(holder, std::move(info));
}

void RemoveTexture(const void* holder)
{
   std::scoped_lock lock(textures_mutex);
   const auto it = textures.find(holder);
   if (it == textures.end())
      return;
   counters.textures.fetch_sub(1, std::memory_order_relaxed);
   counters.bytes.fetch_sub(int64_t(it->second.bytes), std::memory_order_relaxed);
   textures.erase(it);
}
} // namespace Internal

Stats GetStats()
{
   const Internal::Counters& counters = Internal::counters;
   return {
      .textures = uint32_t(std::max<int64_t>(counters.textures.load(std::memory_order_relaxed), 0)),
      .bytes = uint64_t(std::max<int64_t>(counters.bytes.load(std::memory_order_relaxed), 0)),
      .transient_textures = uint32_t(std::max<int64_t>(counters.transient_textures.load(std::memory_order_relaxed), 0)),
      .transient_bytes = uint64_t(std::max<int64_t>(counters.transient_bytes.load(std::memory_order_relaxed), 0)),
      .created = counters.created.load(std::memory_order_relaxed),
      .transient_hits = counters.transient_hits.load(std::memory_order_relaxed),
      .transient_misses = counters.transient_misses.load(std::memory_order_relaxed),
   };
}

std::vector<TextureInfo> GetTextures()
{
   std::vector<TextureInfo> list;
   {
      std::scoped_lock lock(textures_mutex);
      for (const auto& [holder, info] : textures)
         list.push_back(info);
   }
   std::ranges::sort(list, std::greater(), &TextureInfo::bytes);
   return list;
}
} // namespace Allocator
} // namespace Resources
} // namespace Luma
