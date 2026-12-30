#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <optional>

#include "Engine.hpp"
#include "System/MemoryScan.hpp"

// The game's own DLSS, which leaves no TAA for Luma's upscalers and cuts HDR
namespace Youngblood {
struct NativeDlss
{
   std::byte* is_ready = nullptr; // The driver has it, and "r_allowNVIDIANgx" is on
   const std::byte* is_active = nullptr; // It draws
};

// None in a build with other code
inline std::optional<NativeDlss> FindNativeDlss(HMODULE module = nullptr)
{
   using Luma::System::Memory::ANY;
   using Luma::System::Memory::BytePattern;
   using namespace std::string_view_literals;
   // clang-format off
   // Before the device's creation: cmp byte [?], 0; mov byte [ready], 1; jne; mov byte [ready], 0; cmp dword [?], 0; setne byte [?]
   constexpr std::array<BytePattern, 33> READY = {{
      0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0xC6, 0x05, ANY, ANY, ANY, ANY, 0x01, 0x75, 0x07, 0xC6, 0x05, ANY, ANY, ANY, ANY, 0x00, 0x83, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x0F, 0x95, 0x05
   }};
   // NGX's start, after it: cmp byte [ready], 0; je
   constexpr std::array<BytePattern, 27> START = {{
      0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x48, 0x8D, 0x6C, 0x24, 0xA9, 0x48, 0x81, 0xEC, 0xB0, 0x00, 0x00, 0x00, 0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x0F, 0x84
   }};
   constexpr std::array<BytePattern, 16> SETUP = {{0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x57, 0x48, 0x8B, 0xEC}};
   // clang-format on
   constexpr size_t READY_ON = 9, READY_OFF = 18, START_READY = 20, ACTIVE_OFF = 0x10B, ACTIVE_ON = 0x369;
   std::byte* const ready = FindOnly(READY, module);
   std::byte* const start = FindOnly(START, module);
   std::byte* const setup = FindOnly(SETUP, module);
   if (!ready || !start || !setup)
      return std::nullopt;
   const CodePattern patterns[] = {
      {setup + ACTIVE_OFF, "\xC6\x05"sv}, // mov byte [active], 0
      {setup + ACTIVE_OFF + 6, "\x00"sv},
      {setup + ACTIVE_ON, "\xC6\x05"sv},
      {setup + ACTIVE_ON + 6, "\x01"sv},
   };
   if (!HasPatterns(patterns))
      return std::nullopt;
   const auto follow = [](std::byte* offset) { return FollowOffset(offset) + 1; }; // An immediate byte follows each
   const NativeDlss found = {.is_ready = follow(ready + READY_ON), .is_active = follow(setup + ACTIVE_OFF + 2)};
   if (follow(ready + READY_OFF) != found.is_ready || follow(start + START_READY) != found.is_ready || follow(setup + ACTIVE_ON + 2) != found.is_active)
      return std::nullopt;
   return found;
}

// For good, as on a GPU without it: the menu doesn't offer it either. From each device's creation, on its thread: the engine sets the flag before it
// creates the device, and starts NGX after it.
inline void TurnOffNativeDlss(const NativeDlss& found)
{
   std::atomic_ref(*found.is_ready).store(std::byte(0), std::memory_order_relaxed);
}

inline bool IsNativeDlssActive(const NativeDlss& found)
{
   return *static_cast<const volatile std::byte*>(found.is_active) != std::byte(0);
}
} // namespace Youngblood
