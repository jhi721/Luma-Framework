// RayVariables.hpp of DOOM Eternal: what holds a value in a console variable, and the search for the four of ray tracing in the game's executable, whose
// path is the first argument. Built and run by Check.py. Exit code: the failures.
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

#include <Windows.h>

namespace {
// Called after each read of a text, as another thread that runs in between
void (*after_read)() = nullptr;

BOOL ReadMemory(HANDLE process, const void* address, void* buffer, SIZE_T size, SIZE_T* read)
{
   const BOOL is_read = ReadProcessMemory(process, address, buffer, size, read);
   if (after_read && size != sizeof(void*))
      after_read();
   return is_read;
}
} // namespace

#define ReadProcessMemory ReadMemory
#include "RayVariables.hpp"
#undef ReadProcessMemory

namespace {
using DoomEternal::HeldVariable;

// The start of the engine's
struct Object
{
   const char* text = nullptr;
   int32_t integer = 7;
   float number = 0.75f;
};

int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

template <typename Value>
auto Want(std::optional<Value> wanted)
{
   return [wanted](Value) { return wanted; };
}

void CheckInteger()
{
   const auto hold = Want<int32_t>(0);
   const auto release = Want<int32_t>(std::nullopt);
   {
      HeldVariable<int32_t> held;
      Object object{.integer = 1};
      int32_t& value = object.integer;
      held.Update(&value, release);
      const bool is_players = value == 1;
      held.Update(&value, hold);
      held.Update(&value, hold);
      Check("integer: Luma's while wanted, not before", is_players && value == 0);
      held.Update(&value, release);
      const bool is_back = value == 1;
      value = 3;
      held.Update(&value, release);
      Check("integer: the player's is back, and then left alone", is_back && value == 3);
      held.Update(&value, hold);
      held.Update(&value, release);
      Check("integer: the second time gives the newer value of the player back", value == 3);
   }
   {
      HeldVariable<int32_t> held;
      Object object{.integer = 1};
      int32_t& value = object.integer;
      held.Update(&value, hold);
      value = 2;
      held.Update(&value, hold);
      const bool is_held = value == 0;
      held.Update(&value, release);
      Check("integer: another value written while held becomes the player's, under Luma's", is_held && value == 2);
      held.Update(&value, hold);
      value = 3;
      held.Update(&value, release);
      Check("integer: and stays if Luma stops at the same time", value == 3);
   }
   {
      HeldVariable<int32_t> held;
      Object object{.integer = 1};
      int32_t& value = object.integer;
      held.Update(&value, hold);
      held.Update(&value, Want<int32_t>(2));
      const bool is_other = value == 2;
      held.Update(&value, release);
      Check("integer: another value of Luma's keeps the player's", is_other && value == 1);
   }
   {
      HeldVariable<int32_t> held;
      Object object{.integer = 1};
      int32_t& value = object.integer;
      held.Update(&value, Want<int32_t>(1));
      value = 2;
      held.Update(&value, release);
      const bool is_players = value == 2;
      held.Update(&value, hold);
      held.Update(&value, Want<int32_t>(2));
      value = 0;
      held.Update(&value, release);
      Check("integer: the player's own value as Luma's holds nothing", is_players && value == 0);
   }
   {
      // Another thread's write between the read and Luma's
      HeldVariable<int32_t> held;
      Object object{.integer = 1};
      int32_t& value = object.integer;
      int writes = 0;
      const auto hold_late = [&value, &writes](int32_t) {
         if (writes > 0)
            value = 1 + writes--;
         return std::optional(0);
      };
      writes = 1;
      held.Update(&value, hold_late);
      Check("integer: a write during the update doesn't end the hold", value == 0);
      held.Update(&value, release);
      const bool is_kept = value == 2;
      writes = 2;
      held.Update(&value, hold_late);
      const bool is_left = value == 2;
      held.Update(&value, hold);
      const bool is_held = value == 0;
      held.Update(&value, release);
      Check("integer: nor is it lost, and after a second one the next update holds", is_kept && is_left && is_held && value == 2);
      held.Update(&value, hold);
      held.Update(&value, [&value](int32_t) {
         value = 2;
         return std::optional<int32_t>();
      });
      held.Update(&value, release);
      Check("integer: nor one while the player's comes back", value == 2);
      held.Update(&value, [&value](int32_t) {
         value = 0;
         return std::optional(0);
      });
      held.Update(&value, release);
      Check("integer: nor one of the number that Luma is about to write", value == 0);
   }
}

void CheckFloat()
{
   const auto release = Want<float>(std::nullopt);
   const auto lower = [](float players) { return std::optional(players - 1.f); };
   HeldVariable<float> held;
   Object object{.number = 0.25f};
   float& value = object.number;
   held.Update(&value, lower);
   held.Update(&value, lower);
   held.Update(&value, lower);
   const bool is_once = value == -0.75f;
   value = 0.5f;
   held.Update(&value, lower);
   const bool follows = value == -0.5f;
   held.Update(&value, release);
   Check("float: Luma's comes from the player's value, not from its own", is_once && follows && value == 0.5f);

   const float nan = std::bit_cast<float>(0x7FC01234u), other_nan = std::bit_cast<float>(0x7FC04321u);
   value = 0.5f;
   held.Update(&value, Want<float>(nan));
   held.Update(&value, Want<float>(nan));
   held.Update(&value, release);
   bool is_bitwise = value == 0.5f;
   held.Update(&value, Want<float>(0.f));
   value = -0.f;
   held.Update(&value, Want<float>(0.f));
   is_bitwise &= std::bit_cast<uint32_t>(value) == 0;
   held.Update(&value, release);
   is_bitwise &= std::bit_cast<uint32_t>(value) == 0x80000000;
   value = other_nan;
   held.Update(&value, Want<float>(nan));
   is_bitwise &= std::bit_cast<uint32_t>(value) == 0x7FC01234;
   held.Update(&value, release);
   Check("float: compared as bits, with NaN and -0", is_bitwise && std::bit_cast<uint32_t>(value) == 0x7FC04321);
}

void CheckMemory()
{
   const auto hold = Want<int32_t>(0);
   const auto release = Want<int32_t>(std::nullopt);
   HeldVariable<int32_t> held;
   int calls = 0;
   const auto count = [&calls](int32_t) {
      calls++;
      return std::optional(0);
   };
   held.Update(nullptr, count);
   held.Update(reinterpret_cast<int32_t*>(8), count);
   auto* const page = static_cast<int32_t*>(VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
   int32_t& value = page[2]; // After its text, which is null
   int32_t& other_value = page[6];
   value = 1;
   other_value = 3;
   held.Update(reinterpret_cast<int32_t*>(reinterpret_cast<std::byte*>(&value) + 2), count);
   const auto protect = [page](DWORD protection) {
      DWORD previous;
      VirtualProtect(page, 0x1000, protection, &previous);
   };
   protect(PAGE_READONLY);
   held.Update(&value, count);
   protect(PAGE_NOACCESS);
   held.Update(&value, count);
   protect(PAGE_READWRITE);
   Check("memory: nothing is read or written at null, a bad address, or where it can't be written", calls == 0 && value == 1);

   held.Update(&value, hold);
   held.Update(nullptr, hold);
   protect(PAGE_READONLY);
   held.Update(&value, release);
   protect(PAGE_READWRITE);
   const bool is_held = value == 0;
   held.Update(&value, release);
   Check("memory: the player's value outlasts a time without the variable", is_held && value == 1);
   held.Update(&value, hold);
   other_value = 0; // Luma's value, but the player's in this one
   held.Update(&other_value, release);
   Check("memory: another variable doesn't get the first one's value", other_value == 0);
   VirtualFree(page, 0, MEM_RELEASE);
}

// What is there after Luma held a value over the player's, who then chose the text, with the number of `written` if any
template <typename Value>
Value GiveBack(const char* text, Value players, Value lumas, std::optional<Value> written = std::nullopt)
{
   Object object;
   Value& value = *DoomEternal::GetVariableValue<Value>(std::array{reinterpret_cast<std::byte*>(&object)}.data());
   value = players;
   HeldVariable<Value> held;
   held.Update(&value, Want<Value>(lumas));
   object.text = text;
   value = written.value_or(value);
   held.Update(&value, Want<Value>(std::nullopt));
   const Value given = value;
   held.Update(&value, Want<Value>(std::nullopt));
   return std::bit_cast<uint32_t>(given) == std::bit_cast<uint32_t>(value) ? value : Value(-1000);
}

void CheckText()
{
   Check("text: the player's choice of the number that Luma holds stays", GiveBack<int32_t>("0", 1, 0, 0) == 0 && GiveBack<float>("-0.750000", 0.25f, -0.75f, -0.75f) == -0.75f);
   Check("text: its number comes back, not the remembered one", GiveBack<int32_t>("3", 1, 0) == 3 && GiveBack<int32_t>("-2", 1, 0) == -2 && GiveBack<float>("0.1", 0.25f, -0.75f) == 0.1f && GiveBack<float>("2", 0.25f, -0.75f) == 2.f);
   Check("text: a number that was written since is the newer one", GiveBack<int32_t>("3", 1, 0, 2) == 2);

   auto* const pages = static_cast<char*>(VirtualAlloc(nullptr, 0x2000, MEM_RESERVE, PAGE_NOACCESS));
   VirtualAlloc(pages, 0x1000, MEM_COMMIT, PAGE_READWRITE);
   std::memcpy(pages + 0xFFE, "3", 2);
   Check("text: read up to the end of its memory", GiveBack<int32_t>(pages + 0xFFE, 1, 0) == 3);
   std::memcpy(pages + 0xFFE, "33", 2);
   const std::array<const char*, 11> unusable = {nullptr, reinterpret_cast<const char*>(8), pages + 0x1000, pages + 0xFFE, "", " ", "-", "high", "3 high", "99999999999", "0000000000000000000000000000000000000003"};
   bool is_remembered = true;
   for (const char* const text : unusable)
      is_remembered &= GiveBack<int32_t>(text, 1, 0) == 1;
   for (const char* const text : {unusable[0], unusable[1], unusable[2], unusable[4], unusable[7], unusable[8], unusable[10]})
      is_remembered &= GiveBack<float>(text, 0.25f, -0.75f) == 0.25f;
   Check("text: the remembered number without a text that is one, unreadable, empty, garbage or too long", is_remembered);
   VirtualFree(pages, 0, MEM_RELEASE);

   // Not while it is held: Luma's value comes from the remembered one
   static Object object;
   object = {.text = "3", .integer = 1};
   HeldVariable<int32_t> held;
   int32_t seen = 0;
   const auto hold = [&seen](int32_t players) {
      seen = players;
      return std::optional(0);
   };
   static int reads;
   after_read = [] { reads++; };
   held.Update(&object.integer, hold);
   held.Update(&object.integer, hold);
   const bool is_unread = reads == 0 && seen == 1;
   held.Update(&object.integer, Want<int32_t>(std::nullopt));
   const int reads_back = reads;
   held.Update(&object.integer, Want<int32_t>(std::nullopt));
   Check("text: read only when the player's value comes back", is_unread && reads_back > 0 && reads == reads_back);

   // The engine sets the variable to Luma's number right after the read of a text that is already freed
   const auto race = [&](const char* freed, auto engine) {
      object = {.text = "1", .integer = 1};
      held.Update(&object.integer, hold);
      object.text = freed;
      after_read = engine;
      held.Update(&object.integer, Want<int32_t>(std::nullopt));
      after_read = nullptr;
      held.Update(&object.integer, Want<int32_t>(std::nullopt));
      return object.integer;
   };
   const auto set_same = [] {
      object.text = "0";
      object.integer = 0;
      after_read = nullptr;
   };
   const auto set_other = [] {
      object.text = "2";
      object.integer = 2;
      after_read = nullptr;
   };
   Check("text: a change by another thread during the read wins", race("5", +set_same) == 0 && race("1", +set_same) == 0 && race("", +set_same) == 0 && race("5", +set_other) == 2 && race("1", +set_other) == 2);
}

void CheckTextAtPageBorder()
{
   constexpr size_t PAGE = 0x1000;
   // Two pages, and a third that can't be read
   auto* const pages = static_cast<char*>(VirtualAlloc(nullptr, 3 * PAGE, MEM_RESERVE, PAGE_NOACCESS));
   VirtualAlloc(pages, 2 * PAGE, MEM_COMMIT, PAGE_READWRITE);
   const auto read = [pages](std::string_view text, size_t at) {
      std::memset(pages, '7', 2 * PAGE);
      std::memcpy(pages + at, text.data(), text.size());
      return GiveBack<int32_t>(pages + at, 1, 0);
   };
   constexpr std::string_view NUMBER("-123456\0", 8), TOO_LONG("0000000000000000000000000000000000000003\0", 41);
   bool is_read = true, is_long_refused = true;
   for (size_t before = 1; before < NUMBER.size(); before++)
      is_read &= read(NUMBER, PAGE - before) == -123456;
   for (size_t before = 1; before < TOO_LONG.size(); before++)
      is_long_refused &= read(TOO_LONG, PAGE - before) == 1;
   Check("text: read across the border of two pages, wherever it is in the text", is_read);
   Check("text: no longer one is read there", is_long_refused);
   Check("text: read if it ends at the border, whatever is after it", read(NUMBER, PAGE - NUMBER.size()) == -123456 && read(NUMBER, 2 * PAGE - NUMBER.size()) == -123456);
   Check("text: the remembered number if it goes on in a page that can't be read", read("-123456", 2 * PAGE - 7) == 1);
   VirtualFree(pages, 0, MEM_RELEASE);
}

void CheckExecutable(const char* path)
{
   const HMODULE module = LoadLibraryExA(path, nullptr, DONT_RESOLVE_DLL_REFERENCES);
   if (!module)
      return Check("the executable is loaded", false);
   auto* const base = reinterpret_cast<std::byte*>(module);
   const std::optional<DoomEternal::RayVariablesCode> code = DoomEternal::FindRayVariables(module);
   const auto is_at = [base](const void* address, size_t expected) { return address == base + expected; };
   const bool is_found = code && is_at(code->upscale_quality, 0x6688040) && is_at(code->ssr, 0x6687D20) && is_at(code->lod_bias, 0x6686CC0) && is_at(code->min_smoothness, 0x6687EE0);
   Check("the four variables are found", is_found);
   if (!is_found)
      return;

   // The code before the game's start that names each of them: its name at 0x26, the variable at 0x2D, its flags at 0x14
   const auto is_named = [&](size_t constructor, std::string_view name, const void* variable, uint32_t flags) {
      std::byte* const start = base + constructor;
      return DoomEternal::GetOperand<const char>(start, 0x29) == name && DoomEternal::GetOperand<void>(start, 0x30) == variable && std::memcmp(start + 0x16, &flags, sizeof(flags)) == 0;
   };
   Check("they have the names and the flags that are expected", is_named(0x24D7A0, "r_raytracedReflectionsTemporalUpscaleQuality", code->upscale_quality, 0x12) && is_named(0x24CED0, "r_SSR", code->ssr, 0x20012) && is_named(0x2461A0, "r_raytracingTextureLodBias", code->lod_bias, 0x4) && is_named(0x24CF20, "r_SSRMinSmoothness", code->min_smoothness, 0x4));

   const auto is_refused = [&](size_t at, const auto& change) {
      std::array<std::byte, 4> vanilla;
      std::memcpy(vanilla.data(), base + at, vanilla.size());
      const auto changed = change(vanilla);
      Luma::System::Memory::PatchMemory(base + at, changed.data(), changed.size());
      const bool refused = !DoomEternal::FindRayVariables(module);
      Luma::System::Memory::PatchMemory(base + at, vanilla.data(), vanilla.size());
      return refused;
   };
   const auto flip = [](std::array<std::byte, 4> bytes) {
      bytes[0] ^= std::byte{1};
      return bytes;
   };
   const auto move_by = [](int32_t distance) {
      return [distance](std::array<std::byte, 4> bytes) { return std::bit_cast<std::array<std::byte, 4>>(std::bit_cast<int32_t>(bytes) + distance); };
   };
   constexpr std::array<size_t, 6> READS = {0x1C70B83, 0x1C71E37, 0x1C6FD4C, 0x1C724A4, 0x1C5628B, 0x1C72534};
   bool is_other_code = true, is_other_variable = true;
   for (const size_t read : READS)
      is_other_code &= is_refused(read, flip) && is_refused(read + 0x14, flip);
   for (size_t i = 0; i < 4; i++)
      is_other_variable &= is_refused(READS[i] + 3, move_by(0x80));
   Check("refused with other code", is_other_code);
   Check("refused if the smoothness is another number of its constant", is_refused(READS[5] + 0x33, flip));
   Check("refused if two reads name different variables", is_other_variable);
   bool is_unusable = true;
   for (const auto& [read, variable] : {std::pair(READS[4], 0x6686CC0), std::pair(READS[5], 0x6687EE0)})
      is_unusable &= is_refused(read + 3, move_by(0x6687D20 - variable)) && is_refused(read + 3, move_by(4)) && is_refused(read + 3, move_by(0x1000 - variable));
   Check("refused if two variables are the same, unaligned, or not in writable memory", is_unusable);

   Check("no value before the engine has registered them", !DoomEternal::GetVariableValue<int32_t>(code->upscale_quality) && !DoomEternal::GetVariableValue<int32_t>(code->ssr) && !DoomEternal::GetVariableValue<float>(code->lod_bias) && !DoomEternal::GetVariableValue<float>(code->min_smoothness));

   static Object object;
   *const_cast<std::byte**>(code->ssr) = reinterpret_cast<std::byte*>(&object);
   Check("after that the integer and the number", DoomEternal::GetVariableValue<int32_t>(code->ssr) == &object.integer && DoomEternal::GetVariableValue<float>(code->ssr) == &object.number);
}
} // namespace

int main(int count, char** arguments)
{
   CheckInteger();
   CheckFloat();
   CheckMemory();
   CheckText();
   CheckTextAtPageBorder();
   Check("nothing is found in another executable", !DoomEternal::FindRayVariables());
   if (count > 1)
      CheckExecutable(arguments[1]);
   return failures;
}
