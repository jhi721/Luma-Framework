#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>

#include "Engine.hpp"

// The engine's console variables of its ray traced reflections, and what holds Luma's values in them
namespace DoomEternal {
namespace Patterns {
// clang-format off
// Each of them from a read of the variable to what the engine does with it.
// r_raytracedReflectionsTemporalUpscaleQuality, 3 at most: which rays are traced (0x1C70B83), and the constants (0x1C71E37)
constexpr std::array<BytePattern, 43> UPSCALE_QUALITY_RAYS = {{
   0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x4D, 0x8B, 0x46, 0x08, 0xC7, 0x44, 0x24, 0x28, 0x01, 0x00, 0x00, 0x00, 0x8B, 0x48, 0x08, 0xB8, 0x03, 0x00, 0x00, 0x00, 0x3B,
   0xC8, 0x0F, 0x47, 0xC8, 0x49, 0x81, 0xC0, ANY, ANY, ANY, ANY, 0x85, 0xC9, 0x0F, 0x84
}};
constexpr std::array<BytePattern, 33> UPSCALE_QUALITY_CONSTANTS = {{
   0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x0F, 0x57, 0xC0, 0x48, 0x8B, 0x15, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0xCE, 0x8B, 0x78, 0x08, 0xB8, 0x03, 0x00, 0x00, 0x00, 0x3B,
   0xF8, 0x0F, 0x47, 0xF8
}};
// r_SSR: the passes (0x1C6FD4C), and the constants with r_SSRQuality + 1 (0x1C724A4)
constexpr std::array<BytePattern, 29> SSR_PASSES = {{
   0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x83, 0x78, 0x08, 0x00, 0x74, 0x0F, 0x0F, 0x57, 0xC9, 0x0F, 0x2F, 0xC1, 0x76, 0x07, 0xBE, 0x01, 0x00, 0x00, 0x00, 0xEB, 0x02,
   0x33
}};
constexpr std::array<BytePattern, 43> SSR_CONSTANTS = {{
   0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x33, 0xDB, 0x0F, 0x57, 0xC9, 0x44, 0x8B, 0x48, 0x08, 0x45, 0x85, 0xC9, 0x74, 0x13, 0x0F, 0x2F, 0xC1, 0x76, 0x0E, 0x48, 0x8B,
   0x05, ANY, ANY, ANY, ANY, 0x8B, 0x48, 0x08, 0xFF, 0xC1, 0xEB, 0x02, 0x8B, 0xCB, 0x48
}};
// r_raytracingTextureLodBias, which goes into a constant (0x1C5628B)
constexpr std::array<BytePattern, 35> RAY_LOD_BIAS = {{
   0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x49, 0x8B, 0xCF, 0x48, 0x8B, 0x15, ANY, ANY, ANY, ANY, 0xF3, 0x0F, 0x10, 0x50, 0x0C, 0xE8, ANY, ANY, ANY, ANY, 0x80, 0x3D,
   ANY, ANY, ANY, ANY, 0x01, 0x75
}};
// r_SSRMinSmoothness, the third number of the constant "ssrParms" (0x1C72534), its only read
constexpr std::array<BytePattern, 52> MIN_SMOOTHNESS = {{
   0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x45, 0x85, 0xC9, 0x48, 0x8B, 0x15, ANY, ANY, ANY, ANY, 0x0F, 0x57, 0xD2, 0x66, 0x0F, 0x6E, 0xC1, 0x49, 0x8B, 0xCF, 0x0F, 0x5B,
   0xC0, 0xF3, 0x0F, 0x10, 0x48, 0x0C, 0x8B, 0xC3, 0x0F, 0x95, 0xC0, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x28, 0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x20
}};
// clang-format on
} // namespace Patterns

// The engine's pointers to the variables, null until it has registered them
struct RayVariablesCode
{
   std::byte* const* upscale_quality = nullptr; // Integer. 0: rays at the full size, without the game's temporal upscale.
   std::byte* const* ssr = nullptr; // Integer
   std::byte* const* lod_bias = nullptr; // Float
   std::byte* const* min_smoothness = nullptr; // Float. No reflections, of rays or of the screen, at or below it.
};

// None unless all of it is as expected
inline std::optional<RayVariablesCode> FindRayVariables(HMODULE module = nullptr)
{
   const auto find = [module](std::span<const Luma::System::Memory::BytePattern> pattern) {
      auto* const read = FindFunction<std::byte*>(pattern, module);
      return read ? GetOperand<std::byte*>(read, 3) : nullptr;
   };
   const RayVariablesCode code = {
      .upscale_quality = find(Patterns::UPSCALE_QUALITY_RAYS),
      .ssr = find(Patterns::SSR_PASSES),
      .lod_bias = find(Patterns::RAY_LOD_BIAS),
      .min_smoothness = find(Patterns::MIN_SMOOTHNESS),
   };
   const std::array<const void*, 4> variables = {code.upscale_quality, code.ssr, code.lod_bias, code.min_smoothness};
   for (const void* const variable : variables)
   {
      if (reinterpret_cast<uintptr_t>(variable) % alignof(std::byte*) != 0 || !IsVariable(variable) || std::ranges::count(variables, variable) != 1)
         return std::nullopt;
   }
   const bool is_consistent = find(Patterns::UPSCALE_QUALITY_CONSTANTS) == code.upscale_quality && find(Patterns::SSR_CONSTANTS) == code.ssr;
   return is_consistent ? std::optional(code) : std::nullopt;
}

template <typename Value>
concept VariableValue = std::is_same_v<Value, int32_t> || std::is_same_v<Value, float>;

// In the engine's object, from its text, a pointer to characters
template <VariableValue Value>
constexpr size_t VALUE_OFFSET = std::is_same_v<Value, float> ? 0xC : 0x8;

// Null until the engine has registered the variable
template <VariableValue Value>
Value* GetVariableValue(std::byte* const* variable)
{
   std::byte* const object = *variable;
   return object ? reinterpret_cast<Value*>(object + VALUE_OFFSET<Value>) : nullptr;
}

// The number in the text of a variable, none unless all of the text is one. The engine frees the text when it changes: read in a way that can't fault, so
// the number may be of anything while another thread sets the variable.
template <VariableValue Value>
std::optional<Value> ReadVariableText(const Value* value)
{
   constexpr uintptr_t PAGE_SIZE = 0x1000;
   const HANDLE process = GetCurrentProcess();
   const char* text = nullptr;
   if (!ReadProcessMemory(process, reinterpret_cast<const std::byte*>(value) - VALUE_OFFSET<Value>, &text, sizeof(text), nullptr))
      return std::nullopt;
   std::array<char, 32> characters;
   // Apart from what is in the next page, which may not be there and is only read if the text goes on
   const size_t size = std::min<size_t>(characters.size(), PAGE_SIZE - reinterpret_cast<uintptr_t>(text) % PAGE_SIZE);
   if (!ReadProcessMemory(process, text, characters.data(), size, nullptr))
      return std::nullopt;
   const auto* end = static_cast<const char*>(std::memchr(characters.data(), 0, size));
   if (!end && size < characters.size() && ReadProcessMemory(process, text + size, characters.data() + size, characters.size() - size, nullptr))
      end = static_cast<const char*>(std::memchr(characters.data() + size, 0, characters.size() - size));
   if (!end)
      return std::nullopt;
   std::conditional_t<std::is_same_v<Value, float>, double, Value> number; // The engine rounds twice too
   const auto [last, error] = std::from_chars(characters.data(), end, number);
   return error == std::errc() && last == end ? std::optional(static_cast<Value>(number)) : std::nullopt;
}

// Holds Luma's value in one of the engine's variables. Only the number: the engine saves and compares its text, which stays the player's.
// While it is held, a write of the very number that Luma holds can't be told from Luma's own: the text tells when the player's comes back.
template <VariableValue Value>
class HeldVariable
{
public:
   // Once per frame, from one thread at a time. `get_wanted`: from the player's value to Luma's as an optional, none to give the player's back. Maybe called twice.
   template <typename Function>
   void Update(Value* value, Function get_wanted)
   {
      if (reinterpret_cast<uintptr_t>(value) % alignof(Value) != 0 || !IsVariable(value))
         return;
      if (value != held_value)
      {
         held_value = value;
         held_number = players_number = 0;
      }
      // As bits: a NaN or a negative zero is a value like the others
      const std::atomic_ref<uint32_t> variable(reinterpret_cast<uint32_t&>(*value));
      const auto read_text = [value](uint32_t fallback) {
         const std::optional<Value> number = ReadVariableText(value);
         return number ? std::bit_cast<uint32_t>(*number) : fallback;
      };
      for (int tries = 0; tries < 2; tries++)
      {
         uint32_t current = variable.load();
         uint32_t players = current == held_number ? players_number : current;
         const std::optional<Value> wanted = get_wanted(std::bit_cast<Value>(players));
         const bool gives_back = !wanted && current == held_number && held_number != players_number;
         if (gives_back)
            players = read_text(players);
         const uint32_t next = wanted ? std::bit_cast<uint32_t>(*wanted) : players;
         // Not over what another thread wrote meanwhile: that is the player's now, for a second try. One that loses too leaves it to the next update.
         if (next != current && !variable.compare_exchange_strong(current, next))
            continue;
         held_number = next;
         // The engine changes the text before the number. If it did both since the text was read, the text is another one now, and the next update writes its number.
         players_number = gives_back ? read_text(players) : players;
         return;
      }
   }

private:
   Value* held_value = nullptr;
   // The variable's bits after the last update, and the player's. The same while nothing is held or to be given back.
   uint32_t held_number = 0;
   uint32_t players_number = 0;
};
} // namespace DoomEternal
