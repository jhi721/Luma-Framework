#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "System/MemoryScan.hpp"

// The Bink videos. The engine's shaders decode all of them as BT.601 in limited range, which only its Bink 1 file is. Which one a draw shows is
// told by the function that gives the engine's materials a video's frame.
namespace DoomEternal {
using GetVideoFrame = void* (*)(std::byte* video, std::byte* frame);

namespace Patterns {
using Luma::System::Memory::ANY;
using Luma::System::Memory::BytePattern;
// clang-format off
// From its first byte to cmp [rsi + 0x48], 0; je: the video's Bink handle
constexpr std::array<BytePattern, 166> VIDEO_FRAME = {{
   0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x56, 0x48, 0x81, 0xEC, 0xF0, 0x00, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0xD0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x05, ANY, ANY, ANY,
   ANY, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x84, 0x24, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xEA, 0x48, 0x8B, 0xF1, 0xB2, 0x01, 0x48, 0x8D, 0x0D, ANY, ANY, ANY, ANY, 0xE8,
   ANY, ANY, ANY, ANY, 0x45, 0x33, 0xF6, 0x0F, 0x57, 0xF6, 0x84, 0xC0, 0xBF, 0x01, 0x00, 0x00, 0x00, 0x0F, 0x11, 0x74, 0x24, 0x60, 0x44, 0x0F, 0x45, 0xF7, 0x80, 0x7E,
   0x6C, 0x00, 0x0F, 0x11, 0x74, 0x24, 0x70, 0x0F, 0x11, 0xB4, 0x24, 0x80, 0x00, 0x00, 0x00, 0x75, 0x20, 0x48, 0x8B, 0xCE, 0xE8, ANY, ANY, ANY, ANY, 0x84, 0xC0, 0x0F,
   0x84, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0xCE, 0xE8, ANY, ANY, ANY, ANY, 0x84, 0xC0, 0x0F, 0x84, ANY, ANY, ANY, ANY, 0x80, 0x7E, 0x6D, 0x00, 0x75, 0x10, 0x48,
   0x8B, 0xCE, 0xE8, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0xCE, 0xE8, ANY, ANY, ANY, ANY, 0x48, 0x83, 0x7E, 0x48, 0x00, 0x0F, 0x84, ANY, ANY, ANY, ANY
}};
constexpr size_t LOCK_OFFSET = 0x33, ENTER_OFFSET = 0x38; // Of lea rcx, [lock]; call enter
// push rbx; sub rsp, ?; mov rbx, rcx; test dl, dl; je; call [TryEnterCriticalSection]; test eax, eax; jne
constexpr std::array<BytePattern, 23> ENTER = {{
   0x40, 0x53, 0x48, 0x83, 0xEC, ANY, 0x48, 0x8B, 0xD9, 0x84, 0xD2, 0x74, ANY, 0xFF, 0x15, ANY, ANY, ANY, ANY, 0x85, 0xC0, 0x75, ANY
}};
// clang-format on
} // namespace Patterns

struct VideoFunction
{
   GetVideoFrame get_frame = nullptr;
   CRITICAL_SECTION* lock = nullptr; // The engine's for all videos. Whoever closes one has it.
};

// None in a build with other code
inline std::optional<VideoFunction> FindGetVideoFrame(HMODULE module = nullptr)
{
   const std::vector<std::byte*> found = Luma::System::Memory::ScanModuleForPattern(Patterns::VIDEO_FRAME, module);
   if (found.size() != 1)
      return std::nullopt;
   const std::byte* const base = reinterpret_cast<const std::byte*>(module ? module : GetModuleHandleW(nullptr));
   const auto follow = [&](size_t offset) {
      int32_t distance;
      std::memcpy(&distance, found[0] + offset, sizeof(distance));
      return found[0] - base + ptrdiff_t(offset + sizeof(distance)) + distance;
   };
   const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
   const std::span sections(IMAGE_FIRST_SECTION(headers), headers->FileHeader.NumberOfSections);
   const auto is_in = [&](ptrdiff_t address, size_t size, DWORD access) {
      return std::ranges::any_of(sections, [&](const IMAGE_SECTION_HEADER& section) {
         return (section.Characteristics & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE)) == access && address >= ptrdiff_t(section.VirtualAddress) &&
            address + ptrdiff_t(size) <= ptrdiff_t(section.VirtualAddress) + ptrdiff_t(section.Misc.VirtualSize);
      });
   };
   const ptrdiff_t lock = follow(Patterns::LOCK_OFFSET), enter = follow(Patterns::ENTER_OFFSET);
   if (lock % alignof(CRITICAL_SECTION) != 0 || !is_in(lock, sizeof(CRITICAL_SECTION), IMAGE_SCN_MEM_WRITE) || !is_in(enter, Patterns::ENTER.size(), IMAGE_SCN_MEM_EXECUTE) ||
      Luma::System::Memory::ScanForPattern(std::span(base + enter, Patterns::ENTER.size()), std::span(Patterns::ENTER)).empty())
      return std::nullopt;
   return VideoFunction{.get_frame = reinterpret_cast<GetVideoFrame>(found[0]), .lock = reinterpret_cast<CRITICAL_SECTION*>(const_cast<std::byte*>(base) + lock)};
}

struct VideoFrame
{
   uint64_t luma_plane = 0; // Its VkImage
   bool limited_range = false;
};

// Of what the function got and gave. None while the video shows nothing.
inline std::optional<VideoFrame> ReadVideoFrame(const std::byte* video, const std::byte* frame)
{
   constexpr size_t BINK = 0x48, LUMA_PLANE = 0x8;
   constexpr size_t IMAGE = 0xE8; // The planes are images of one size. One that follows the resolution scale has a pointer to more there.
   constexpr size_t LUMA_SCALE = 0x90; // In the 16 floats of the file's own matrix, from 0x60 on: 1 in full range, 255 / 219 in limited range
   const auto read = [](const std::byte* from, auto value) {
      std::memcpy(&value, from, sizeof(value));
      return value;
   };
   const std::byte* const bink = read(video + BINK, static_cast<const std::byte*>(nullptr));
   const std::byte* const luma_plane = read(frame + LUMA_PLANE, static_cast<const std::byte*>(nullptr));
   if (!bink || !luma_plane)
      return std::nullopt;
   const float luma_scale = read(bink + LUMA_SCALE, 0.f);
   return VideoFrame{.luma_plane = read(luma_plane + IMAGE, uint64_t()), .limited_range = luma_scale > 1.1f && luma_scale < 1.2f};
}

// The luma planes of the last videos in limited range. Any other is in full range, also one of which nothing is known.
class LimitedPlanes
{
public:
   // At each frame of a video: a new one may have the handle of a plane that's gone
   void Set(const VideoFrame& video)
   {
      if (video.luma_plane == 0)
         return;
      auto place = std::ranges::find(planes, video.luma_plane);
      if (!video.limited_range)
      {
         if (place != planes.end())
            *place = 0;
         return;
      }
      if (place == planes.end())
         place = std::ranges::find(planes, uint64_t());
      if (place == planes.end())
         --place;
      *place = video.luma_plane;
      std::rotate(planes.begin(), place, place + 1);
   }

   bool Has(uint64_t plane) const { return plane != 0 && std::ranges::contains(planes, plane); }

private:
   std::array<uint64_t, 16> planes = {}; // The last one first. Each video has two.
};

class VideoRanges
{
public:
   // In place of the engine's function, which has its lock from start to end. Kept until its Bink handle is read: another thread may close the video.
   template <typename Original>
   void* OnFrame(CRITICAL_SECTION& engine_lock, const Original& original, std::byte* video, std::byte* frame)
   {
      EnterCriticalSection(&engine_lock);
      void* const result = original(video, frame);
      if (const std::optional<VideoFrame> read = ReadVideoFrame(video, frame))
      {
         const std::scoped_lock lock(mutex);
         limited.Set(*read);
      }
      LeaveCriticalSection(&engine_lock);
      return result;
   }

   bool IsLimited(uint64_t luma_plane) const
   {
      const std::scoped_lock lock(mutex);
      return limited.Has(luma_plane);
   }

private:
   mutable std::mutex mutex; // Taken last: nothing is called with it
   LimitedPlanes limited;
};

// The videos' shaders' "surfaceUniforms", of which only "binkhasalpha" is changed
using SurfaceConstants = std::array<float, 16>;

// For Luma's shaders (Video.hlsl): the game's decoding, with the alpha as it was
inline void MarkLimited(SurfaceConstants* constants)
{
   float& has_alpha = (*constants)[12];
   has_alpha = has_alpha > 0.f ? -2.f : -1.f;
}
} // namespace DoomEternal
