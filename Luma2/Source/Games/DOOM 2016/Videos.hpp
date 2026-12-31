#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

#include "Common/Math.hpp"
#include "Engine.hpp"

// The Bink videos in the UI and in the world. The engine's shaders decode all of them as BT.601 in limited range, which only its Bink 1 files are.
// Which one a draw shows is told by the function that gives the engine a video's frame.
namespace Doom {
using Luma::Math::float4;

using GetVideoFrame = void* (*)(std::byte* video, std::byte* frame, uint32_t time);

namespace Patterns {
// clang-format off
// After the prologue: mov ebx, r8d; mov r15, rdx; mov rsi, rcx; cmp byte [rcx + 0x65], 0; je; call; jmp; the frame zeroed; cmp [rcx + 0x38], rax; je
constexpr std::array<BytePattern, 61> VIDEO_FRAME = {{
   0x41, 0x8B, 0xD8, 0x4C, 0x8B, 0xFA, 0x48, 0x8B, 0xF1, 0x80, 0x79, 0x65, 0x00, 0x74, 0x0A, 0xE8, ANY, ANY, ANY, ANY, ANY, ANY, ANY, ANY, ANY, 0x33, 0xC0, 0x48, 0x89, 0x45,
   0x97, 0x48, 0x89, 0x45, 0x9F, 0x48, 0x89, 0x45, 0xA7, 0x48, 0x89, 0x45, 0xAF, 0x48, 0x89, 0x45, 0xB7, 0x48, 0x89, 0x45, 0xBF, 0x48, 0x39, 0x41, 0x38, 0x0F, 0x84, ANY,
   ANY, ANY, ANY
}};
// clang-format on
constexpr size_t VIDEO_FRAME_PROLOGUE = 0x3B;
} // namespace Patterns

// Null in a build with other code
inline std::byte* FindGetVideoFrame(HMODULE module = nullptr)
{
   constexpr std::array<uint8_t, 4> START = {0x48, 0x8B, 0xC4, 0x55}; // mov rax, rsp; push rbp
   std::byte* const found = FindOnly(Patterns::VIDEO_FRAME, module);
   std::byte* const function = found ? found - Patterns::VIDEO_FRAME_PROLOGUE : nullptr;
   return function && std::memcmp(function, START.data(), START.size()) == 0 ? function : nullptr;
}

struct VideoFrame
{
   uint64_t luma_plane = 0; // Its VkImage
   bool full_range = false;
};

// Of what the function got and gave. None while the video shows nothing.
inline std::optional<VideoFrame> ReadVideoFrame(const std::byte* video, const std::byte* frame)
{
   constexpr size_t BINK = 0x38, LUMA_PLANE = 0x8, IMAGE = 0xE0;
   constexpr size_t LUMA_SCALE = 0x90; // In the 16 floats of the file's own matrix, from 0x60 on: 1 in full range, 255 / 219 in limited range
   const auto read = [](const std::byte* from, auto value) {
      std::memcpy(&value, from, sizeof(value));
      return value;
   };
   const std::byte* const bink = read(video + BINK, static_cast<const std::byte*>(nullptr));
   const std::byte* const luma_plane = read(frame + LUMA_PLANE, static_cast<const std::byte*>(nullptr));
   if (!bink || !luma_plane)
      return std::nullopt;
   return VideoFrame{.luma_plane = read(luma_plane + IMAGE, uint64_t()), .full_range = read(bink + LUMA_SCALE, 0.f) == 1.f};
}

// "binkyuvcolor2blend"'s only constant, a color that its shader clamps to 1 and a factor, with a mark for Luma's shader: the largest channel is 65536. The
// clamp makes it 1, so the game's shader draws the same with it. None for black.
inline std::optional<float4> MarkLimitedRange(const float4& color2)
{
   constexpr float MARK = 65536.f;
   const auto clamp = [](float value) { return std::clamp(value, 0.f, 1.f); };
   const float largest = std::max({clamp(color2.x), clamp(color2.y), clamp(color2.z)});
   if (!(largest > 0.f))
      return std::nullopt;
   const auto mark = [&](float value) { return clamp(value) == largest ? MARK : clamp(value) / largest; };
   return float4{mark(color2.x), mark(color2.y), mark(color2.z), color2.w * largest};
}
} // namespace Doom
