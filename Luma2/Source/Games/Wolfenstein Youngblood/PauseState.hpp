#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "Engine.hpp"
#include "System/MemoryScan.hpp"

// Whether the game is paused, from its executable: no pass tells, as the pause menu is one more layer of the UI
namespace Youngblood {
struct PauseLocation
{
   const std::byte* game = nullptr; // Where the engine keeps its idGameLocal*. Null for an unknown build.
   uint32_t paused = 0; // The offset of its "gameIsPaused". Only a solo game that was started offline pauses.
};

inline PauseLocation FindPause(HMODULE module = nullptr)
{
   using Luma::System::Memory::ANY;
   using Luma::System::Memory::BytePattern;
   // clang-format off
   // The main thread's loop: mov rcx, [game]; mov rdx, [rcx]; mov r8, [rdx + 0x250]
   constexpr std::array<BytePattern, 17> GAME = {{0x48, 0x8B, 0x0D, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0x11, 0x4C, 0x8B, 0x82, 0x50, 0x02, 0x00, 0x00}};
   // idGameLocal's test for a pause, each frame: cmp [r14 + paused], bl; je, and mov [r14 + paused], bl; test bl, bl; je
   constexpr std::array<BytePattern, 9> COMPARED = {{0x41, 0x38, 0x9E, 0x1A, 0xFB, 0x0B, 0x00, 0x0F, 0x84}};
   constexpr std::array<BytePattern, 11> WRITTEN = {{0x41, 0x88, 0x9E, 0x1A, 0xFB, 0x0B, 0x00, 0x84, 0xDB, 0x0F, 0x84}};
   // clang-format on
   std::byte* const game = FindOnly(GAME, module);
   std::byte* const compared = FindOnly(COMPARED, module);
   std::byte* const written = FindOnly(WRITTEN, module);
   constexpr size_t BRANCH = 9;
   if (!game || !compared || !written || FollowOffset(compared + BRANCH) != written)
      return {};
   return {.game = FollowOffset(game + 3), .paused = 0xBFB1A};
}

// Any thread. The engine may free the object during this: reads that can fail, not pointers to follow.
inline bool IsPaused(const PauseLocation& location)
{
   const auto read = [](const std::byte* address, auto& value) {
      SIZE_T size = 0;
      return address && ReadProcessMemory(GetCurrentProcess(), address, &value, sizeof(value), &size) && size == sizeof(value);
   };
   const std::byte* game = nullptr;
   uint8_t paused = 0;
   return read(location.game, game) && game && read(game + location.paused, paused) && paused == 1;
}
} // namespace Youngblood
