// DOOM Eternal's code that tells the videos' range (Videos.hpp): on made up memory and, given their paths, in the game's executables. Built and run by
// Check.py. Exit code: the failures.
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>

#include "Videos.hpp"

namespace {
using namespace DoomEternal;

int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

void Write(std::byte* to, auto value)
{
   std::memcpy(to, &value, sizeof(value));
}

void CheckFrame()
{
   std::array<std::byte, 0x100> video = {}, frame = {}, bink = {}, image = {};
   Check("a video that shows nothing", !ReadVideoFrame(video.data(), frame.data()));
   Write(video.data() + 0x48, bink.data());
   Check("one without a frame yet", !ReadVideoFrame(video.data(), frame.data()));
   Write(frame.data() + 8, image.data());
   Write(image.data() + 0xE8, uint64_t(77));
   const auto is_limited = [&](float luma_scale) {
      Write(bink.data() + 0x90, luma_scale);
      const auto read = ReadVideoFrame(video.data(), frame.data());
      return read && read->luma_plane == 77 && read->limited_range;
   };
   Check("a video's image, and limited range", is_limited(1.16412f) && is_limited(255.f / 219.f));
   Check("full range, and any other scale as that", !is_limited(1.f) && !is_limited(0.f) && !is_limited(1.05f) && !is_limited(1.3f) && !is_limited(std::numeric_limits<float>::quiet_NaN()));
   Write(video.data() + 0x48, static_cast<std::byte*>(nullptr));
   Check("a closed one", !ReadVideoFrame(video.data(), frame.data()));
}

void CheckPlanes()
{
   LimitedPlanes planes;
   Check("an unknown plane, and none, are in full range", !planes.Has(1) && !planes.Has(0));
   planes.Set({0, true});
   Check("no plane isn't kept", !planes.Has(0));
   for (uint64_t plane = 1; plane <= 16; plane++)
      planes.Set({plane, true});
   for (int i = 0; i < 100; i++)
      planes.Set({16 - uint64_t(i % 2), true});
   const auto has_all = [&](uint64_t first, uint64_t last) {
      bool all = true;
      for (uint64_t plane = first; plane <= last; plane++)
         all &= planes.Has(plane);
      return all;
   };
   Check("16 of them, however often two are set again", has_all(1, 16));
   planes.Set({1, true});
   planes.Set({17, true});
   Check("one more takes the place of the one set longest ago", has_all(1, 1) && !planes.Has(2) && has_all(3, 17));
   planes.Set({9, false});
   planes.Set({18, false});
   Check("a handle that a full range video has now, and only that", !planes.Has(9) && !planes.Has(18) && has_all(3, 8) && has_all(10, 17));
   planes.Set({17, true});
   planes.Set({19, true});
   Check("the free place is taken first, also after a repeat", has_all(1, 1) && has_all(3, 8) && has_all(10, 17) && planes.Has(19));
}

// Who has the engine's lock when the Bink handle is read
CRITICAL_SECTION engine_lock;
std::byte* bink_page = nullptr;
bool read_with_lock = false;

bool HasLock()
{
   return engine_lock.OwningThread == reinterpret_cast<HANDLE>(uintptr_t(GetCurrentThreadId()));
}

LONG CALLBACK OnException(EXCEPTION_POINTERS* info)
{
   const EXCEPTION_RECORD& record = *info->ExceptionRecord;
   if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.ExceptionInformation[1] - reinterpret_cast<ULONG_PTR>(bink_page) >= 0x1000)
      return EXCEPTION_CONTINUE_SEARCH;
   read_with_lock = HasLock();
   DWORD old;
   VirtualProtect(bink_page, 0x1000, PAGE_READWRITE, &old);
   return EXCEPTION_CONTINUE_EXECUTION;
}

void CheckLock()
{
   InitializeCriticalSection(&engine_lock);
   bink_page = static_cast<std::byte*>(VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   std::array<std::byte, 0x100> video = {}, frame = {}, image = {};
   Write(bink_page + 0x90, 1.16412f);
   Write(image.data() + 0xE8, uint64_t(77));
   DWORD old;
   VirtualProtect(bink_page, 0x1000, PAGE_NOACCESS, &old);
   void* const handler = AddVectoredExceptionHandler(1, OnException);
   VideoRanges ranges;
   bool called_with_lock = false;
   const auto original = [&](std::byte* of, std::byte* to) -> void* {
      called_with_lock = HasLock();
      EnterCriticalSection(&engine_lock); // As the engine's
      Write(of + 0x48, bink_page);
      Write(to + 8, image.data());
      LeaveCriticalSection(&engine_lock);
      return to;
   };
   void* const result = ranges.OnFrame(engine_lock, original, video.data(), frame.data());
   RemoveVectoredExceptionHandler(handler);
   Check("the engine's lock is held from the engine's function to the read of the Bink handle", called_with_lock && read_with_lock);
   Check("and given back, with the function's result", engine_lock.OwningThread == nullptr && result == frame.data());
   Check("the draw is told", ranges.IsLimited(77) && !ranges.IsLimited(78));
   Write(bink_page + 0x90, 1.f);
   ranges.OnFrame(engine_lock, original, video.data(), frame.data());
   Check("also of a new video with the same handle", !ranges.IsLimited(77));
   VirtualFree(bink_page, 0, MEM_RELEASE);
   DeleteCriticalSection(&engine_lock);
}

void CheckConstants()
{
   SurfaceConstants constants;
   constants.fill(7.f);
   SurfaceConstants opaque = constants;
   opaque[12] = 0.f;
   MarkLimited(&constants);
   MarkLimited(&opaque);
   bool rest = true;
   for (size_t i = 0; i < constants.size(); i++)
      rest &= i == 12 || (constants[i] == 7.f && opaque[i] == 7.f);
   Check("the mark for the shader: -2 with alpha, -1 without, the rest as it was", constants[12] == -2.f && opaque[12] == -1.f && rest);
}

void CheckExecutable(const wchar_t* path, bool is_sandbox)
{
   const HMODULE module = LoadLibraryExW(path, nullptr, DONT_RESOLVE_DLL_REFERENCES);
   if (!module)
      return Check("the executable is loaded", false);
   auto* const base = reinterpret_cast<std::byte*>(module);
   const uint32_t function = is_sandbox ? 0x1E352F0 : 0x1BFE340, lock = is_sandbox ? 0x69FD0F0 : 0x5E04638, enter = is_sandbox ? 0x40CF70 : 0x3E4DE0;
   const auto found = FindGetVideoFrame(module);
   std::printf("     %ls\n", path);
   Check("what gives a video's frame, and the videos' lock", found && reinterpret_cast<std::byte*>(found->get_frame) == base + function && reinterpret_cast<std::byte*>(found->lock) == base + lock);
   const auto is_refused = [&](uint32_t rva, auto changed) {
      decltype(changed) vanilla;
      std::memcpy(&vanilla, base + rva, sizeof(vanilla));
      Luma::System::Memory::PatchMemory(base + rva, &changed, sizeof(changed));
      const bool refused = !FindGetVideoFrame(module);
      Luma::System::Memory::PatchMemory(base + rva, &vanilla, sizeof(vanilla));
      return refused;
   };
   bool refused = true;
   for (const uint32_t rva : {function, function + 0x32, function + 0x37, function + 0x9E, enter + 9, enter + 19})
      refused &= is_refused(rva, base[rva] ^ std::byte{1});
   Check("refused with a byte of either function changed", refused);
   const auto point_lock = [&](uint32_t target) { return is_refused(function + 0x33, int32_t(target - (function + 0x37))); };
   Check("refused with a lock in the code, between two, or outside of the executable", point_lock(function & ~7u) && point_lock(lock + 4) && point_lock(0x7FFFFFF8) && point_lock(uint32_t(-0x1000)));
   Check("found again", FindGetVideoFrame(module).has_value());
}
} // namespace

int wmain(int count, wchar_t** arguments)
{
   CheckFrame();
   CheckPlanes();
   CheckLock();
   CheckConstants();
   Check("none in another executable", !FindGetVideoFrame());
   for (int i = 1; i < count; i++)
      CheckExecutable(arguments[i], std::wcsstr(arguments[i], L"SandBox") != nullptr);
   return failures;
}
