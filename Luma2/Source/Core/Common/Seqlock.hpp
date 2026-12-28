#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include <Windows.h>

namespace Luma {
// A value that many threads read and few write, without a lock's shared cache line: a reader that met a write reads again.
// Zeroed memory has to be a valid T.
template <typename T>
class Seqlock
{
   static_assert(std::is_trivially_copyable_v<T>);

public:
   T Load() const
   {
      while (true)
      {
         const uint32_t before = version.load(std::memory_order_acquire);
         const T value = Read();
         std::atomic_thread_fence(std::memory_order_acquire);
         if (before % 2 == 0 && version.load(std::memory_order_relaxed) == before)
            return value;
         YieldProcessor();
      }
   }

   // For a value no other thread writes at the same time. It has no locked instruction: one waits until all the writes before it have
   // left the core, which takes over 100 ns after a write to write-combined memory.
   void StoreAlone(const T& value)
   {
      // Even if two threads did, it ends at an even version
      const uint32_t writing = version.load(std::memory_order_relaxed) | 1;
      version.store(writing, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_release);
      Write(value);
      version.store(writing + 1, std::memory_order_release);
   }

   // `function` changes the value; other writers wait for it
   template <typename Function>
   void Update(Function&& function)
   {
      uint32_t before = version.load(std::memory_order_relaxed);
      while (before % 2 != 0 || !version.compare_exchange_weak(before, before + 1, std::memory_order_acquire, std::memory_order_relaxed))
      {
         YieldProcessor();
         before = version.load(std::memory_order_relaxed);
      }
      std::atomic_thread_fence(std::memory_order_release);
      T value = Read();
      function(value);
      Write(value);
      version.store(before + 2, std::memory_order_release);
   }

private:
   static constexpr size_t WORDS = (sizeof(T) + sizeof(uint64_t) - 1) / sizeof(uint64_t);

   T Read() const
   {
      std::array<uint64_t, WORDS> copied;
      for (size_t i = 0; i < WORDS; i++)
         copied[i] = words[i].load(std::memory_order_relaxed);
      T value;
      std::memcpy(&value, copied.data(), sizeof(value));
      return value;
   }

   void Write(const T& value)
   {
      std::array<uint64_t, WORDS> copied = {};
      std::memcpy(copied.data(), &value, sizeof(value));
      for (size_t i = 0; i < WORDS; i++)
         words[i].store(copied[i], std::memory_order_relaxed);
   }

   std::atomic<uint32_t> version = 0; // Odd during a write
   std::array<std::atomic<uint64_t>, WORDS> words = {};
};
} // namespace Luma
