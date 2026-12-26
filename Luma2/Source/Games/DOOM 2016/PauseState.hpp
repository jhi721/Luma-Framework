#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "Engine.hpp"

// Whether the game is paused, from its executable: no pass tells, as the pause menu is one more layer of the UI
namespace Doom {
struct PauseLocation
{
   const std::byte* game = nullptr; // Where the engine keeps its idGameLocal*. Null for an unknown build.
   uint32_t paused_time = 0; // The offset of idGameLocal's "gamePausedTime", -1 while it runs
};

inline PauseLocation FindPause(HMODULE module = nullptr)
{
   using Luma::System::Memory::ANY;
   using Luma::System::Memory::BytePattern;
   // clang-format off
   // mov rcx, [rip + game]; test rcx, rcx; jz; mov rax, [rcx]; call [rax + ?]; mov dl, 1; lea rcx, [rip + ?]
   constexpr std::array<BytePattern, 26> GAME = {{
      0x48, 0x8B, 0x0D, ANY, ANY, ANY, ANY, 0x48, 0x85, 0xC9, 0x74, 0x09, 0x48, 0x8B, 0x01, 0xFF, 0x90, ANY, ANY, ANY, ANY, 0xB2, 0x01, 0x48, 0x8D, 0x0D
   }};
   // idGameLocal's frame: cmp dword [r15 + gamePausedTime], -1; jnz; test al, al; jnz; mov rax, [r15]; mov r8d, 1
   constexpr std::array<BytePattern, 31> PAUSED_TIME = {{
      0x41, 0x83, 0xBF, ANY, ANY, ANY, ANY, 0xFF, 0x0F, 0x85, ANY, ANY, ANY, ANY, 0x84, 0xC0, 0x0F, 0x85, ANY, ANY, ANY, ANY, 0x49, 0x8B, 0x07, 0x41, 0xB8, 0x01, 0x00, 0x00, 0x00
   }};
   // clang-format on
   std::byte* const game = FindOnly(GAME, module);
   const std::byte* const paused_time = FindOnly(PAUSED_TIME, module);
   if (!game || !paused_time)
      return {};
   PauseLocation location = {.game = FollowOffset(game + 3)};
   std::memcpy(&location.paused_time, paused_time + 3, sizeof(location.paused_time));
   return location;
}

// Any thread. The engine frees the object when it leaves a level, maybe during this: a read that can fail, not a pointer to follow.
inline bool IsPaused(const PauseLocation& location)
{
   const auto read = [](const std::byte* address, auto& value) {
      SIZE_T size = 0;
      return address && ReadProcessMemory(GetCurrentProcess(), address, &value, sizeof(value), &size) && size == sizeof(value);
   };
   const std::byte* game = nullptr;
   int32_t paused_time = -1;
   return read(location.game, game) && game && read(game + location.paused_time, paused_time) && paused_time != -1;
}
} // namespace Doom
