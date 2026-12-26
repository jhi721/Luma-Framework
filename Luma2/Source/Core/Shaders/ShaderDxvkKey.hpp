#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "Utils/Hash.hpp"

// DXVK's own name for the D3D shader a SPIR-V module was made from. It hashes the D3D bytecode, while the SPIR-V changes with DXVK's version and
// options, the GPU and the game's state. "FS_" and 40 hex digits up to DXVK 2.x, "fs." and 32 from 3.0 on: the two can't be made from each other.
// D3D9's from 3.0 on also hash DXVK's options, which differ per GPU vendor: a replacement needs the key of each.
namespace Luma::Shaders::DxvkKey {
// The length of the key `text` starts with, 0 without one
constexpr size_t Match(std::string_view text)
{
   const auto is_hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
   const auto match = [&](std::string_view name, char first, char last, char separator, size_t digits) -> size_t {
      const size_t stage = size_t(std::ranges::find_if_not(name, [&](char c) { return c >= first && c <= last; }) - name.begin());
      // "fs", or "tcs" and "tes" for hull and domain shaders
      if (stage < 2 || stage > 3 || stage >= name.size() || name[stage] != separator)
         return 0;
      const std::string_view hash = name.substr(stage + 1);
      const size_t length = size_t(std::ranges::find_if_not(hash, is_hex) - hash.begin());
      return length == digits ? stage + 1 + digits : 0;
   };
   if (const size_t length = match(text, 'a', 'z', '.', 32))
      return length;
   constexpr std::string_view FIXED_FUNCTION = "FF_"; // D3D9's fixed function, up to 2.x: the hash is the state's
   const size_t prefix = text.starts_with(FIXED_FUNCTION) ? FIXED_FUNCTION.size() : 0;
   const size_t length = match(text.substr(prefix), 'A', 'Z', '_', 40);
   return length != 0 ? prefix + length : 0;
}

// In `bytecode` itself. Empty for what isn't DXVK's SPIR-V, and for its own shaders (presentation, clears, fixed function from 3.0 on).
std::string_view Find(std::span<const uint8_t> bytecode);
// The define a replacement file named by several keys tells them apart with: "_fs_<hash>"
std::string GetDefine(std::string_view key);

// What replacement files and the variants know the key by, in place of a bytecode hash
constexpr uint32_t GetHash(std::string_view key)
{
   return Utils::Hash::CRC32(key);
}
} // namespace Luma::Shaders::DxvkKey
