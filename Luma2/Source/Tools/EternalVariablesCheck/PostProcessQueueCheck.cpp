// PostProcessQueue.hpp of DOOM Eternal: the search for the choice of the post process' queue and its variable in the game's executable and in its sandbox's, whose
// paths are the arguments, and the value that is held there. Built and run by Check.py. Exit code: the failures.
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Windows.h>

#include "PostProcessQueue.hpp"

namespace {
// The start of the engine's
struct Object
{
   const char* text = nullptr;
   int32_t integer = 2;
   float number = 2.f;
};

// Where it all is in an executable
struct Build
{
   const char* name = nullptr;
   size_t choose_queue = 0;
   size_t swapchain_read = 0;
   size_t variable = 0;
   size_t constructor = 0; // The code before the game's start that names the variable
};

constexpr std::array<Build, 2> BUILDS = {{
   {.name = "the game", .choose_queue = 0x1CDE740, .swapchain_read = 0x1D0A024, .variable = 0x66EADC0, .constructor = 0x25ED90},
   {.name = "the sandbox", .choose_queue = 0x1F48950, .swapchain_read = 0x1FC0FD4, .variable = 0x731AF40, .constructor = 0x26D930},
}};
constexpr size_t SPARE_CODE = 0x1000; // The start of the code, which nothing here looks at

int failures = 0;

void Check(const std::string& name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name.c_str());
   failures += !passed;
}

void CheckHold()
{
   Object object;
   auto* pointer = reinterpret_cast<std::byte*>(&object);
   const DoomEternal::PostProcessQueueCode code = {.async_post_process = &pointer};
   DoomEternal::HeldVariable<int32_t> held;
   DoomEternal::HoldPostProcessQueue(code, false, &held);
   Check("hold: the game's value stays without frame generation", object.integer == 2);
   DoomEternal::HoldPostProcessQueue(code, true, &held);
   bool is_off = object.integer == 0;
   for (const int32_t written : {1, 2, 0, 2})
   {
      object.integer = written;
      DoomEternal::HoldPostProcessQueue(code, true, &held);
      is_off &= object.integer == 0;
   }
   Check("hold: off with it, also after the engine writes the variable", is_off);
   Check("hold: only the integer is written", !object.text && object.number == 2.f);
   pointer = nullptr;
   DoomEternal::HoldPostProcessQueue(code, true, &held);
   Check("hold: nothing happens before the engine has registered the variable", object.integer == 0);
}

void CheckExecutable(const char* path, const Build& build)
{
   const std::string name = std::string(build.name) + ": ";
   const HMODULE module = LoadLibraryExA(path, nullptr, DONT_RESOLVE_DLL_REFERENCES);
   if (!module)
      return Check(name + "the executable is loaded", false);
   auto* const base = reinterpret_cast<std::byte*>(module);
   const size_t read = build.choose_queue + 0x70;
   const std::optional<DoomEternal::PostProcessQueueCode> code = DoomEternal::FindPostProcessQueueCode(module);
   const bool is_found = code && reinterpret_cast<std::byte*>(code->choose_queue) == base + build.choose_queue && reinterpret_cast<const std::byte*>(code->async_post_process) == base + build.variable;
   Check(name + "the function and the variable are found", is_found);
   if (!is_found)
      return;

   // The constructor has the name at 0x26, the variable at 0x2D, the flags at 0x14
   std::byte* const constructor = base + build.constructor;
   const uint32_t flags = 2;
   Check(name + "both reads are of the variable with the name r_asyncPostProcess, an integer", DoomEternal::GetOperand<const char>(constructor, 0x29) == std::string_view("r_asyncPostProcess") && DoomEternal::GetOperand<void>(constructor, 0x30) == code->async_post_process && DoomEternal::GetOperand<void>(base + read, 3) == code->async_post_process && DoomEternal::GetOperand<void>(base + build.swapchain_read, 3) == code->async_post_process && std::memcmp(constructor + 0x16, &flags, sizeof(flags)) == 0);

   struct Change
   {
      size_t at = 0;
      std::vector<std::byte> bytes;
   };

   const auto is_refused = [&](std::vector<Change> changes) {
      const auto swap = [base](Change& change) {
         const std::vector<std::byte> previous(base + change.at, base + change.at + change.bytes.size());
         Luma::System::Memory::PatchMemory(base + change.at, change.bytes.data(), change.bytes.size());
         change.bytes = previous;
      };
      for (Change& change : changes)
         swap(change);
      const bool refused = !DoomEternal::FindPostProcessQueueCode(module);
      for (Change& change : changes)
         swap(change);
      return refused;
   };
   const auto flip = [base](size_t at) { return Change{.at = at, .bytes = {base[at] ^ std::byte{1}}}; };
   // Moves the operand of a read
   const auto move_by = [base](size_t at, int32_t distance) {
      int32_t operand;
      std::memcpy(&operand, base + at + 3, sizeof(operand));
      operand += distance;
      Change change = {.at = at + 3, .bytes = std::vector<std::byte>(sizeof(operand))};
      std::memcpy(change.bytes.data(), &operand, sizeof(operand));
      return change;
   };
   // The same code in another place, where its operand is still the variable
   const auto copy = [base](size_t from, size_t size, size_t to, bool is_read) {
      Change change = {.at = to, .bytes = std::vector<std::byte>(base + from, base + from + size)};
      if (is_read)
      {
         int32_t operand;
         std::memcpy(&operand, change.bytes.data() + 3, sizeof(operand));
         operand += int32_t(from) - int32_t(to);
         std::memcpy(change.bytes.data() + 3, &operand, sizeof(operand));
      }
      return change;
   };
   const Change second_start = copy(build.choose_queue, DoomEternal::Patterns::CHOOSE_QUEUE.size(), SPARE_CODE, false);
   const Change second_read = copy(read, DoomEternal::Patterns::CHOOSE_QUEUE_READ.size(), SPARE_CODE, true);
   const Change second_swapchain_read = copy(build.swapchain_read, DoomEternal::Patterns::SWAPCHAIN_READ.size(), SPARE_CODE, true);
   Check(name + "refused with other code", is_refused({flip(build.choose_queue)}) && is_refused({flip(read + 0xC)}) && is_refused({flip(build.swapchain_read + 0x14)}));
   Check(name + "refused with a second match of any pattern", is_refused({second_start}) && is_refused({second_read}) && is_refused({second_swapchain_read}));
   Check(name + "refused if the read is at another distance from the function's start", is_refused({second_read, flip(read)}) && is_refused({second_start, flip(build.choose_queue)}));
   Check(name + "the swapchain's read may be anywhere", !is_refused({second_swapchain_read, flip(build.swapchain_read)}));
   Check(name + "refused if the reads name different variables", is_refused({move_by(read, 0x80)}) && is_refused({move_by(build.swapchain_read, 0x80)}));
   const auto is_refused_at = [&](int32_t distance) { return is_refused({move_by(read, distance), move_by(build.swapchain_read, distance)}); };
   Check(name + "refused if both name something unaligned, or not in writable memory", is_refused_at(4) && is_refused_at(int32_t(SPARE_CODE) - int32_t(build.variable)));
   Check(name + "another variable that both name is taken", !is_refused_at(0x80));
   Check(name + "no value before the engine has registered it", !DoomEternal::GetVariableValue<int32_t>(code->async_post_process));
}
} // namespace

int main(int count, char** arguments)
{
   CheckHold();
   Check("nothing is found in another executable", !DoomEternal::FindPostProcessQueueCode());
   for (size_t i = 0; i < BUILDS.size() && int(i) + 1 < count; i++)
      CheckExecutable(arguments[i + 1], BUILDS[i]);
   return failures;
}
