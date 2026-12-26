#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

#include "Log/Log.hpp"
#include "Utils/Files.hpp"

// What Luma learned about the game's images, kept in a file for the next start: an image can't change once the game has it
namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
struct KnownHeader
{
   uint32_t version = 0; // Of the entries' layout
   uint32_t rules = 0; // Hash of the game's options they come from: some are others once those change
};

template <typename Entry>
struct KnownImages
{
   KnownHeader header;
   std::vector<Entry> entries;
};

// Empty when there's no file of this version
template <typename Entry>
KnownImages<Entry> ReadKnownImages(const std::filesystem::path& path, uint32_t version, size_t max)
{
   static_assert(std::is_trivially_copyable_v<Entry>);
   KnownImages<Entry> known;
   std::ifstream file(path, std::ios::binary);
   if (!file.read(reinterpret_cast<char*>(&known.header), sizeof(known.header)) || known.header.version != version)
      return {};
   for (Entry entry; known.entries.size() < max && file.read(reinterpret_cast<char*>(&entry), sizeof(entry));)
      known.entries.push_back(entry);
   return known;
}

template <typename Entry>
void WriteKnownImages(const std::filesystem::path& path, const KnownHeader& header, const std::vector<Entry>& entries)
{
   std::string bytes(reinterpret_cast<const char*>(&header), sizeof(header));
   bytes.append(reinterpret_cast<const char*>(entries.data()), entries.size() * sizeof(Entry));
   if (const std::error_code error = Utils::Files::WriteAtomically(path, bytes))
      Log::Error("Upgrades: {} couldn't be written ({})", path.filename().string(), error.message());
}

inline uint32_t HashValues(std::span<const uint32_t> values, uint32_t hash = 2166136261u)
{
   for (const uint32_t value : values)
      hash = (hash ^ value) * 16777619u;
   return hash;
}
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
