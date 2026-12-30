#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Luma {
// A statistic counted on hot paths by several threads at once, and rarely read: threads add to cache lines of their own
class StripedCounter
{
public:
   static constexpr size_t STRIPES = 16;

   // The calling thread's, for other counters too
   static size_t GetStripe()
   {
      static std::atomic<uint32_t> next = 0;
      thread_local const size_t stripe = next.fetch_add(1, std::memory_order_relaxed) % STRIPES;
      return stripe;
   }

   // Not a locked instruction, which is slow after a write to write-combined memory: when more threads than stripes count at once, some
   // of it is lost
   void Add()
   {
      std::atomic<uint32_t>& count = stripes[GetStripe()].count;
      count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
   }

   uint32_t Get() const
   {
      uint32_t total = 0;
      for (const Stripe& stripe : stripes)
         total += stripe.count.load(std::memory_order_relaxed);
      return total;
   }

private:
   struct alignas(64) Stripe
   {
      std::atomic<uint32_t> count = 0;
      std::array<uint8_t, 64 - sizeof(count)> padding = {};
   };

   std::array<Stripe, STRIPES> stripes;
};
} // namespace Luma
