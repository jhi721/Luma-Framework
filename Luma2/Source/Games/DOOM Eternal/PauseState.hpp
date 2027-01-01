#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

#include "Engine.hpp"

// Whether the game is paused, from its executable: no pass tells, as the pause menu is one more layer of the UI
namespace DoomEternal {
struct PauseLocation
{
   const std::byte* map = nullptr; // Where the engine keeps its idMapInstanceLocal* (0x45F7370). Null for an unknown build.
   // Offsets in it
   uint32_t paused_time = 0; // The game's time at the start of the pause, -1 while it runs (0x1252B8)
   uint32_t state = 0; // 0xAE618
   uint32_t is_server = 0; // Not one of another player's match, where a menu doesn't stop the game (0xAE80D)
};

inline PauseLocation FindPause(HMODULE module = nullptr)
{
   using Luma::System::Memory::ANY;
   using Luma::System::Memory::BytePattern;
   // clang-format off
   // The map is freed (0x668434): cmp [map], rax; jne; lea rdx, [?]
   constexpr std::array<BytePattern, 12> MAP = {{0x48, 0x39, 0x05, ANY, ANY, ANY, ANY, 0x75, ANY, 0x48, 0x8D, 0x15}};
   // The only two writes of the paused time, in the map's frame. The start (0x6E31B2): mov [r14 + paused_time], rax; cmp [r14 + ?], r?d; jle
   constexpr std::array<BytePattern, 15> SET = {{0x49, 0x89, 0x86, ANY, ANY, ANY, ANY, 0x45, 0x39, ANY, ANY, ANY, ANY, ANY, 0x7E}};
   // The end (0x6E32B6): mov qword [r14 + paused_time], -1; mov [r14 + is_stopped], r?b
   constexpr std::array<BytePattern, 18> CLEARED = {{0x49, 0xC7, 0x86, ANY, ANY, ANY, ANY, 0xFF, 0xFF, 0xFF, 0xFF, 0x45, 0x88, ANY, ANY, ANY, ANY, ANY}};
   // The same frame (0x6E23CF): cmp dword [r14 + state], 3; jne; mov rcx, [?]; mov rax, [rcx]; call [rax + ?]
   constexpr std::array<BytePattern, 22> STATE = {{
      0x41, 0x83, 0xBE, ANY, ANY, ANY, ANY, 0x03, 0x75, ANY, 0x48, 0x8B, 0x0D, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0x01, 0xFF, 0x90
   }};
   // The map's start (0x6D55B0): movzx eax, byte [rcx + 0x15]; mov [r15 + is_server], al; the same for the next byte, isClient
   constexpr std::array<BytePattern, 18> IS_SERVER = {{
      0x0F, 0xB6, 0x41, 0x15, 0x41, 0x88, 0x87, ANY, ANY, ANY, ANY, 0x0F, 0xB6, 0x41, 0x16, 0x41, 0x88, 0x87
   }};
   // clang-format on
   auto* const map = FindFunction<std::byte*>(MAP, module);
   const auto* const set = FindFunction<std::byte*>(SET, module);
   const auto* const cleared = FindFunction<std::byte*>(CLEARED, module);
   const auto* const state = FindFunction<std::byte*>(STATE, module);
   const auto* const is_server = FindFunction<std::byte*>(IS_SERVER, module);
   if (!map || !set || !cleared || !state || !is_server)
      return {};
   const auto read_offset = [](const std::byte* from) {
      uint32_t offset;
      std::memcpy(&offset, from, sizeof(offset));
      return offset;
   };
   const PauseLocation location = {
      .map = GetOperand<std::byte>(map, 3),
      .paused_time = read_offset(set + 3),
      .state = read_offset(state + 3),
      .is_server = read_offset(is_server + 7),
   };
   // The flag that stops the map's clock (0x125CAB), 0x9F3 after the paused time in both known builds
   const uint32_t is_stopped = read_offset(cleared + 14);
   const bool is_consistent = read_offset(cleared + 3) == location.paused_time && is_stopped - location.paused_time < 0x2000;
   return is_consistent && IsVariable(location.map) ? location : PauseLocation{};
}

// What the map's object has
struct PauseParts
{
   int32_t state = 0; // 3: the level runs. 4 once it is being freed.
   uint8_t is_server = 0;
   int64_t paused_time = -1;
};

// None without a map, or if any of it can't be read. Any thread. The engine frees the object when it leaves a level, maybe during this: reads that can fail,
// not pointers to follow.
inline std::optional<PauseParts> ReadPauseParts(const PauseLocation& location)
{
   const auto read = [](const std::byte* address, auto& value) {
      SIZE_T size = 0;
      return address && ReadProcessMemory(GetCurrentProcess(), address, &value, sizeof(value), &size) && size == sizeof(value);
   };
   const std::byte* map = nullptr;
   PauseParts parts;
   const bool is_read = read(location.map, map) && map && read(map + location.state, parts.state) && read(map + location.is_server, parts.is_server) && read(map + location.paused_time, parts.paused_time);
   return is_read ? std::optional(parts) : std::nullopt;
}

// Anything unknown is no pause: one that isn't there would stop the generation in play
inline bool IsPaused(const PauseLocation& location)
{
   const std::optional<PauseParts> parts = ReadPauseParts(location);
   return parts && parts->state == 3 && parts->is_server == 1 && parts->paused_time != -1;
}
} // namespace DoomEternal
