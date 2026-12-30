#pragma once

#include <array>
#include <atomic>
#include <cstddef>

#include "Engine.hpp"
#include "System/MemoryScan.hpp"

// The game's own DLSS, which leaves no TAA for Luma's upscalers and cuts HDR
namespace Youngblood {
// The engine's flag that the driver has it and "r_allowNVIDIANgx" is on. Null in a build with other code.
inline std::byte* FindNativeDlss(HMODULE module = nullptr)
{
   using Luma::System::Memory::ANY;
   using Luma::System::Memory::BytePattern;
   // clang-format off
   // Before the device's creation: cmp byte [?], 0; mov byte [ready], 1; jne; mov byte [ready], 0; cmp dword [?], 0; setne byte [?]
   constexpr std::array<BytePattern, 33> READY = {{
      0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0xC6, 0x05, ANY, ANY, ANY, ANY, 0x01, 0x75, 0x07, 0xC6, 0x05, ANY, ANY, ANY, ANY, 0x00, 0x83, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x0F, 0x95, 0x05
   }};
   // NGX's start, after it: cmp byte [ready], 0; je
   constexpr std::array<BytePattern, 27> START = {{
      0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x48, 0x8D, 0x6C, 0x24, 0xA9, 0x48, 0x81, 0xEC, 0xB0, 0x00, 0x00, 0x00, 0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x0F, 0x84
   }};
   // clang-format on
   constexpr size_t READY_ON = 9, READY_OFF = 18, START_READY = 20;
   std::byte* const ready = FindOnly(READY, module);
   std::byte* const start = FindOnly(START, module);
   if (!ready || !start)
      return nullptr;
   const auto follow = [](std::byte* offset) { return FollowOffset(offset) + 1; }; // An immediate byte follows each
   std::byte* const is_ready = follow(ready + READY_ON);
   return follow(ready + READY_OFF) == is_ready && follow(start + START_READY) == is_ready ? is_ready : nullptr;
}

// For good, as on a GPU without it: the menu doesn't offer it either. From each device's creation, on its thread: the engine sets the flag before it
// creates the device, and starts NGX after it.
inline void TurnOffNativeDlss(std::byte* is_ready)
{
   std::atomic_ref(*is_ready).store(std::byte(0), std::memory_order_relaxed);
}
} // namespace Youngblood
