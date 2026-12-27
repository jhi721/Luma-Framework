#include "Shaders/ShaderCode.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <windows.h>

#include "Log/Log.hpp"

namespace Luma {
namespace Shaders {
#ifdef _WIN64
struct StoredCode::Entry
{
   std::vector<uint8_t> bytes;
};
#else
struct StoredCode::Entry
{
   HANDLE section = nullptr; // In the page file, never closed
   uint32_t offset = 0;
   uint32_t size = 0;
};
#endif

namespace {
std::mutex mutex; // Never held with another lock
std::unordered_map<uint64_t, StoredCode::Entry> entries; // By hash and size. Never removed: StoredCode points to them.

#ifndef _WIN64
constexpr uint32_t SECTION_SIZE = 16 << 20;
constexpr uint32_t VIEW_ALIGNMENT = 64 << 10; // The allocation granularity
constexpr uint32_t CODE_ALIGNMENT = 16;

// With `mutex` held
HANDLE section = nullptr;
uint32_t section_size = 0;
uint32_t section_used = 0;

struct Mapping
{
   void* base = nullptr;
   uint8_t* bytes = nullptr;
};

Mapping Map(const StoredCode::Entry& entry, DWORD access)
{
   const uint32_t skipped = entry.offset % VIEW_ALIGNMENT;
   void* const base = MapViewOfFile(entry.section, access, 0, entry.offset - skipped, skipped + entry.size);
   return {base, base ? static_cast<uint8_t*>(base) + skipped : nullptr};
}

// With `mutex` held
bool Write(StoredCode::Entry& entry, std::span<const uint8_t> bytecode)
{
   const uint32_t size = uint32_t(bytecode.size());
   if (!section || section_size - section_used < size)
   {
      const uint32_t new_size = std::max(SECTION_SIZE, size);
      const HANDLE created = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, new_size, nullptr);
      if (!created)
         return false;
      section = created;
      section_size = new_size;
      section_used = 0;
   }
   entry = {.section = section, .offset = section_used, .size = size};
   const Mapping mapping = Map(entry, FILE_MAP_WRITE);
   if (!mapping.base)
      return false;
   std::memcpy(mapping.bytes, bytecode.data(), size);
   UnmapViewOfFile(mapping.base);
   section_used = std::min(section_size, (section_used + size + CODE_ALIGNMENT - 1) / CODE_ALIGNMENT * CODE_ALIGNMENT);
   return true;
}
#endif
} // namespace

StoredCode::View::~View()
{
   if (mapping)
      UnmapViewOfFile(mapping);
}

StoredCode::View StoredCode::Read() const
{
   if (!entry)
      return {};
#ifdef _WIN64
   return {entry->bytes, nullptr};
#else
   const Mapping mapping = Map(*entry, FILE_MAP_READ);
   if (!mapping.base)
   {
      Log::Error("Shaders: no address space to read a shader's code of {} bytes (error {})", entry->size, GetLastError());
      return {};
   }
   return {{mapping.bytes, entry->size}, mapping.base};
#endif
}

StoredCode KeepCode(uint32_t hash, std::span<const uint8_t> bytecode)
{
   if (bytecode.empty())
      return {};
#ifndef _WIN64
   DWORD error = 0;
#endif
   {
      std::scoped_lock lock(mutex);
      const auto [it, added] = entries.try_emplace(uint64_t(hash) << 32 | uint32_t(bytecode.size()));
#ifdef _WIN64
      if (added)
         it->second.bytes.assign(bytecode.begin(), bytecode.end());
      return StoredCode(&it->second);
#else
      if (!added || Write(it->second, bytecode))
         return StoredCode(&it->second);
      error = GetLastError();
      entries.erase(it);
#endif
   }
#ifndef _WIN64
   Log::Error("Shaders: couldn't keep the code of 0x{:08X} (error {})", hash, error);
   return {};
#endif
}
} // namespace Shaders
} // namespace Luma
