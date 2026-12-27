#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace Luma {
namespace Shaders {
// A shader's code, kept for the process's lifetime. In 32-bit processes it's outside of the address space, which thousands of shaders
// would take hundreds of MB of: it's there only while a view of it is.
class StoredCode
{
public:
   struct Entry;

   // Empty when the address space has no room for it
   class View
   {
   public:
      View() = default;

      // `new_mapping` is what to unmap, null for code that stays in memory
      View(std::span<const uint8_t> new_bytes, const void* new_mapping) : bytes(new_bytes), mapping(new_mapping) {}

      View(View&& other) noexcept : bytes(std::exchange(other.bytes, {})), mapping(std::exchange(other.mapping, nullptr)) {}

      View& operator=(View&& other) noexcept
      {
         std::swap(bytes, other.bytes);
         std::swap(mapping, other.mapping);
         return *this;
      }

      ~View();

      std::span<const uint8_t> Get() const { return bytes; }

      operator std::span<const uint8_t>() const { return bytes; }

   private:
      std::span<const uint8_t> bytes;
      const void* mapping = nullptr;
   };

   StoredCode() = default;

   explicit StoredCode(const Entry* new_entry) : entry(new_entry) {}

   bool IsEmpty() const { return entry == nullptr; }

   // Any thread
   View Read() const;

private:
   const Entry* entry = nullptr;
};

// Any thread. `hash` is the code's (Utils::Hash::CRC32): the same code is kept once, whoever asks. Empty if it couldn't be.
StoredCode KeepCode(uint32_t hash, std::span<const uint8_t> bytecode);
} // namespace Shaders
} // namespace Luma
