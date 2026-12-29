#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "Engine.hpp"
#include "System/MemoryScan.hpp"

// Whether the game is paused, from its executable: no pass tells, as the pause menu is one more layer of the UI
namespace Wolfenstein2 {
struct PauseLocation
{
   const std::byte* game = nullptr; // Where the engine keeps its idGameLocal*. Null for an unknown build.
   uint32_t sound_world = 0; // The offset of idGameLocal's "soundWorld"
   uint8_t running = 0; // The offset of its flag that each frame of the game sets, or clears if it's paused. 1 in a new one.
};

inline PauseLocation FindPause(HMODULE module = nullptr)
{
   using Luma::System::Memory::ANY;
   using Luma::System::Memory::BytePattern;
   // clang-format off
   // mov rax, [game]; jmp; lea rcx, [common]; call rdx; mov rcx, [rax]; mov rdx, [rcx + 0x60]; lea r8, [vtable]; cmp rcx, r8; jne; mov rax, [rax + soundWorld]
   constexpr std::array<BytePattern, 44> GAME = {{
      0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0xEB, 0x09, 0x48, 0x8D, 0x0D, ANY, ANY, ANY, ANY, 0xFF, 0xD2, 0x48, 0x8B, 0x08, 0x48, 0x8B, 0x51, 0x60,
      0x4C, 0x8D, 0x05, ANY, ANY, ANY, ANY, 0x49, 0x3B, 0xC8, 0x75, 0x09, 0x48, 0x8B, 0x80, ANY, ANY, ANY, ANY
   }};
   // The two ends of idGameLocal's test for a pause: mov rcx, [r14 + soundWorld]; mov rax, [rcx]; lea, [vtable]; cmp; jne; mov byte [rcx + running], 0 or 1
   constexpr std::array<BytePattern, 26> PAUSED = {{
      0x49, 0x8B, 0x8E, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0x01, 0x48, 0x8D, 0x35, ANY, ANY, ANY, ANY, 0x48, 0x3B, 0xC6, 0x75, 0x09, 0xC6, 0x41, ANY, 0x00
   }};
   constexpr std::array<BytePattern, 26> RUNNING = {{
      0x49, 0x8B, 0x8E, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0x01, 0x48, 0x8D, 0x15, ANY, ANY, ANY, ANY, 0x48, 0x3B, 0xC2, 0x75, 0x06, 0xC6, 0x41, ANY, 0x01
   }};
   // clang-format on
   constexpr size_t GAME_SOUND_WORLD = 40, SOUND_WORLD = 3, FLAG = 24;
   std::byte* const game = FindOnly(GAME, module);
   const std::byte* const paused = FindOnly(PAUSED, module);
   const std::byte* const running = FindOnly(RUNNING, module);
   if (!game || !paused || !running)
      return {};
   const auto read_offset = [](const std::byte* from) {
      uint32_t offset;
      std::memcpy(&offset, from, sizeof(offset));
      return offset;
   };
   const uint32_t sound_world = read_offset(paused + SOUND_WORLD);
   if (sound_world != read_offset(running + SOUND_WORLD) || sound_world != read_offset(game + GAME_SOUND_WORLD) || paused[FLAG] != running[FLAG])
      return {};
   return {.game = FollowOffset(game + 3), .sound_world = sound_world, .running = uint8_t(paused[FLAG])};
}

// Any thread. The engine frees both objects when it leaves a level, maybe during this: reads that can fail, not pointers to follow.
inline bool IsPaused(const PauseLocation& location)
{
   const auto read = [](const std::byte* address, auto& value) {
      SIZE_T size = 0;
      return address && ReadProcessMemory(GetCurrentProcess(), address, &value, sizeof(value), &size) && size == sizeof(value);
   };
   const std::byte* game = nullptr;
   const std::byte* sound_world = nullptr;
   uint8_t running = 1;
   return read(location.game, game) && game && read(game + location.sound_world, sound_world) && sound_world && read(sound_world + location.running, running) && running == 0;
}
} // namespace Wolfenstein2
