// The frame's start in Engine.hpp and PauseState.hpp of DOOM Eternal: the search for both in the game's executable and in its sandbox's, whose paths are the
// arguments, the call that Luma replaces, and the pause in a map's object made up here. Built and run by Check.py. Exit code: the failures.
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <Windows.h>

#include "Engine.hpp"
#include "PauseState.hpp"

namespace {
using Luma::System::Memory::PatchMemory;

// Where it all is in an executable
struct Build
{
   const char* name = nullptr;
   size_t frame_start = 0; // The pattern's, 6 before the call
   size_t frame_start_target = 0;
   size_t map_read = 0;
   size_t set = 0;
   size_t cleared = 0;
   size_t state_read = 0;
   size_t is_server_read = 0;
   size_t map = 0;
   uint32_t paused_time = 0;
   uint32_t state = 0;
   uint32_t is_server = 0;
};

constexpr std::array<Build, 2> BUILDS = {{
   {.name = "the game", .frame_start = 0x43D830, .frame_start_target = 0x3E9EA0, .map_read = 0x668434, .set = 0x6E31B2, .cleared = 0x6E32B6, .state_read = 0x6E23CF, .is_server_read = 0x6D55B0, .map = 0x45F7370, .paused_time = 0x1252B8, .state = 0xAE618, .is_server = 0xAE80D},
   {.name = "the sandbox", .frame_start = 0x47DC5E, .frame_start_target = 0x412300, .map_read = 0x6DE14D, .set = 0x76693C, .cleared = 0x766A4B, .state_read = 0x765AAF, .is_server_read = 0x753E5E, .map = 0x5103F60, .paused_time = 0x1257D8, .state = 0xAEB20, .is_server = 0xAED35},
}};
// Each on a page of its own, unlike those
constexpr Build MADE_UP = {.name = "made up", .paused_time = 0x3008, .state = 0x1010, .is_server = 0x2021};
constexpr size_t SPARE_CODE = 0x1000; // The start of the code, which nothing here looks at

int failures = 0;

void Check(const std::string& name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name.c_str());
   failures += !passed;
}

// ---- The replaced call ----

constexpr uint64_t ENGINE_TIME = 0x123456789ABCDEF0; // All 64 bits matter
std::string calls;

uint64_t GetEngineTime()
{
   calls += "engine ";
   return ENGINE_TIME;
}

void StartLumasFrame()
{
   calls += "Luma ";
}

void CheckCall()
{
   // sub rsp, 0x28; call +8; add rsp, 0x28; ret; 3 bytes; jmp [rip]; the address
   constexpr size_t CALL = 4, ADDRESS = 23;
   std::array<uint8_t, ADDRESS + sizeof(void*)> code = {0x48, 0x83, 0xEC, 0x28, 0xE8, 0x08, 0, 0, 0, 0x48, 0x83, 0xC4, 0x28, 0xC3, 0xCC, 0xCC, 0xCC, 0xFF, 0x25, 0, 0, 0, 0};
   auto* const engine = &GetEngineTime;
   std::memcpy(code.data() + ADDRESS, &engine, sizeof(engine));
   auto* const caller = static_cast<std::byte*>(VirtualAlloc(nullptr, code.size(), MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
   if (!caller)
      return Check("call: there is memory for it", false);
   std::memcpy(caller, code.data(), code.size());
   const auto run = reinterpret_cast<uint64_t (*)()>(caller);
   const bool is_engines = run() == ENGINE_TIME && calls == "engine ";
   calls.clear();
   Check("call: replaced", is_engines && DoomEternal::InstallFrameStart(caller + CALL, &StartLumasFrame));
   const uint64_t time = run();
   Check("call: Luma's runs once, then the engine's once", calls == "Luma engine ");
   Check("call: the caller gets all of the engine's time", time == ENGINE_TIME);
   Check("call: nothing but a call is replaced", !DoomEternal::InstallFrameStart(caller, &StartLumasFrame) && caller[0] == std::byte{0x48});
}

// ---- The pause ----

void CheckPause(const Build& build)
{
   const std::string name = std::string("pause, ") + build.name + "'s offsets: ";
   constexpr size_t PAGE = 0x1000;
   const size_t size = build.paused_time + PAGE;
   auto* const object = static_cast<std::byte*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
   if (!object)
      return Check(name + "there is memory for a map", false);
   const std::byte* map = nullptr;
   const DoomEternal::PauseLocation location = {.map = reinterpret_cast<const std::byte*>(&map), .paused_time = build.paused_time, .state = build.state, .is_server = build.is_server};
   // The bytes around each of them are set, so that another size or place shows
   const auto fill = [&](int32_t state, uint8_t is_server, int64_t paused_time) {
      std::memset(object, 0x55, size);
      std::memcpy(object + build.state, &state, sizeof(state));
      std::memcpy(object + build.is_server, &is_server, sizeof(is_server));
      std::memcpy(object + build.paused_time, &paused_time, sizeof(paused_time));
   };
   const auto is_paused = [&](int32_t state, uint8_t is_server, int64_t paused_time) {
      fill(state, is_server, paused_time);
      return DoomEternal::IsPaused(location);
   };
   fill(3, 1, 5000);
   Check(name + "none without a map", !DoomEternal::IsPaused(location) && !DoomEternal::ReadPauseParts(location));
   map = object;
   // The last one has -1 in its lower half only
   Check(name + "paused at any time", is_paused(3, 1, 5000) && is_paused(3, 1, 0) && is_paused(3, 1, 0x1FFFFFFFF));
   Check(name + "not while the game runs", !is_paused(3, 1, -1));
   bool is_any_state = false;
   for (const int32_t state : {0, 1, 2, 4, 5, 0x103})
      is_any_state |= is_paused(state, 1, 5000);
   Check(name + "not while a level is loaded or freed", !is_any_state);
   Check(name + "not in another player's match", !is_paused(3, 0, 5000) && !is_paused(3, 0x55, 5000));
   fill(2, 1, 0x1FFFFFFFF);
   const std::optional<DoomEternal::PauseParts> parts = DoomEternal::ReadPauseParts(location);
   Check(name + "the parts are the object's", parts && parts->state == 2 && parts->is_server == 1 && parts->paused_time == 0x1FFFFFFFF);

   bool is_read = false;
   for (const uint32_t offset : {build.state, build.is_server, build.paused_time})
   {
      std::byte* const page = object + offset / PAGE * PAGE;
      fill(3, 1, 5000);
      VirtualFree(page, PAGE, MEM_DECOMMIT);
      is_read |= DoomEternal::IsPaused(location) || DoomEternal::ReadPauseParts(location);
      VirtualAlloc(page, PAGE, MEM_COMMIT, PAGE_READWRITE);
   }
   Check(name + "not if a part of it can't be read", !is_read);
   VirtualFree(object, 0, MEM_RELEASE);
   Check(name + "not in a map that was freed", !DoomEternal::IsPaused(location) && !DoomEternal::ReadPauseParts(location));
   map = reinterpret_cast<const std::byte*>(~uintptr_t{0} - build.paused_time - 0x100);
   Check(name + "not with a pointer to nowhere", !DoomEternal::IsPaused(location));
}

// ---- The executables ----

void CheckExecutable(const char* path, const Build& build)
{
   const std::string name = std::string(build.name) + ": ";
   const HMODULE module = LoadLibraryExA(path, nullptr, DONT_RESOLVE_DLL_REFERENCES);
   if (!module)
      return Check(name + "the executable is loaded", false);
   auto* const base = reinterpret_cast<std::byte*>(module);
   const size_t call = build.frame_start + 6;

   struct Change
   {
      size_t at = 0;
      std::vector<std::byte> bytes;
   };

   // With the changes, which are undone
   const auto with = [base](std::vector<Change> changes, auto test) {
      const auto swap = [base](Change& change) {
         const std::vector<std::byte> previous(base + change.at, base + change.at + change.bytes.size());
         PatchMemory(base + change.at, change.bytes.data(), change.bytes.size());
         change.bytes = previous;
      };
      for (Change& change : changes)
         swap(change);
      const bool result = test();
      for (Change& change : changes)
         swap(change);
      return result;
   };
   const auto flip = [base](size_t at) { return Change{.at = at, .bytes = {base[at] ^ std::byte{1}}}; };
   const auto copy = [base](size_t from, size_t size) { return Change{.at = SPARE_CODE, .bytes = std::vector<std::byte>(base + from, base + from + size)}; };
   // Adds to an offset in the code
   const auto move_by = [base](size_t at, int32_t distance) {
      int32_t offset;
      std::memcpy(&offset, base + at, sizeof(offset));
      offset += distance;
      Change change = {.at = at, .bytes = std::vector<std::byte>(sizeof(offset))};
      std::memcpy(change.bytes.data(), &offset, sizeof(offset));
      return change;
   };

   const auto has_start = [&] { return DoomEternal::FindFrameStart(module) == base + call; };
   const auto has_no_start = [&] { return !DoomEternal::FindFrameStart(module); };
   const bool is_start_found = has_start();
   Check(name + "the frame's start is found, a call of the engine's time", is_start_found && DoomEternal::GetOperand<std::byte>(base + call, 1) == base + build.frame_start_target);
   Check(name + "no frame's start with other code", with({flip(build.frame_start)}, has_no_start) && with({flip(call)}, has_no_start) && with({flip(call + 5)}, has_no_start) && with({flip(build.frame_start_target)}, has_no_start));
   Check(name + "no frame's start with a second match of either pattern", with({copy(build.frame_start, DoomEternal::Patterns::FRAME_START.size())}, has_no_start) && with({copy(build.frame_start_target, DoomEternal::Patterns::FRAME_START_TARGET.size())}, has_no_start));
   Check(name + "no frame's start if the call goes elsewhere", with({move_by(call + 1, 0x10)}, has_no_start));

   const DoomEternal::PauseLocation pause = DoomEternal::FindPause(module);
   const bool is_pause_found = pause.map == base + build.map && pause.paused_time == build.paused_time && pause.state == build.state && pause.is_server == build.is_server;
   Check(name + "the map and its offsets are found", is_pause_found);
   const auto has_no_pause = [&] { return !DoomEternal::FindPause(module).map; };
   const std::array<std::pair<size_t, size_t>, 5> reads = {{{build.map_read, 12}, {build.set, 15}, {build.cleared, 18}, {build.state_read, 22}, {build.is_server_read, 18}}};
   bool is_other_refused = true, is_second_refused = true;
   for (const auto& [at, size] : reads)
   {
      is_other_refused &= with({flip(at)}, has_no_pause);
      is_second_refused &= with({copy(at, size)}, has_no_pause);
   }
   Check(name + "no pause with other code", is_other_refused && with({flip(build.state_read + 7)}, has_no_pause));
   Check(name + "no pause with a second match of any pattern", is_second_refused);
   Check(name + "no pause if its start and its end have different offsets", with({move_by(build.set + 3, 8)}, has_no_pause) && with({move_by(build.cleared + 3, 8)}, has_no_pause));
   Check(name + "no pause if the stop flag is elsewhere", with({move_by(build.cleared + 14, 0x2000)}, has_no_pause) && with({move_by(build.cleared + 14, -0x1000)}, has_no_pause));
   Check(name + "no pause if the map isn't in writable memory", with({move_by(build.map_read + 3, int32_t(SPARE_CODE) - int32_t(build.map))}, has_no_pause));
   const auto follows = [&] {
      const DoomEternal::PauseLocation moved = DoomEternal::FindPause(module);
      return moved.map == base + build.map && moved.paused_time == build.paused_time + 8 && moved.state == build.state + 16 && moved.is_server == build.is_server + 32;
   };
   Check(name + "the offsets are the code's", with({move_by(build.set + 3, 8), move_by(build.cleared + 3, 8), move_by(build.state_read + 3, 16), move_by(build.is_server_read + 7, 32)}, follows));
   Check(name + "no pause before there is a map", is_pause_found && !DoomEternal::IsPaused(pause));
   Check(name + "the frame's start and the pause don't need each other", with({flip(build.set)}, has_start) && with({flip(call)}, [&] { return DoomEternal::FindPause(module).map != nullptr; }));

   if (!is_start_found || !DoomEternal::InstallFrameStart(base + call, &StartLumasFrame))
      return Check(name + "its call is replaced", false);
   const void* destination; // After the stub's jmp [rip]
   std::memcpy(&destination, DoomEternal::GetOperand<std::byte>(base + call, 1) + 6, sizeof(destination));
   Check(name + "its call goes to Luma's, and Luma's to the engine's", destination == reinterpret_cast<const void*>(&DoomEternal::OnFrameStart) && reinterpret_cast<std::byte*>(DoomEternal::frame_start.engine) == base + build.frame_start_target);
}
} // namespace

int main(int count, char** arguments)
{
   CheckCall();
   for (const Build& build : BUILDS)
      CheckPause(build);
   CheckPause(MADE_UP);
   Check("no pause in an unknown build", !DoomEternal::IsPaused({}) && !DoomEternal::ReadPauseParts({}));
   Check("nothing is found in another executable", !DoomEternal::FindFrameStart() && !DoomEternal::FindPause().map);
   for (size_t i = 0; i < BUILDS.size() && int(i) + 1 < count; i++)
      CheckExecutable(arguments[i + 1], BUILDS[i]);
   return failures;
}
