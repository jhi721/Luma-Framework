#include "Effects/SuperResolution/Vulkan/VulkanRefusals.hpp"

#include <algorithm>
#include <utility>

namespace Luma::Effects::SR::Vulkan {
bool Refusals::CanAsk(const Request& request, Time now, bool another_runs)
{
   const auto found = std::ranges::find(known, request, &Known::request);
   if (found == known.end() || !found->Holds(now, another_runs))
      return true;
   std::rotate(found, found + 1, known.end());
   refused = true;
   return false;
}

void Refusals::Refuse(const Request& request, Refusal refusal, Time now)
{
   constexpr size_t MAX_KNOWN = 16; // Of the draws a game alternates between
   Known entry = {.request = request, .refusal = std::move(refusal)};
   if (const auto found = std::ranges::find(known, request, &Known::request); found != known.end())
   {
      entry.delay = found->delay * 2;
      known.erase(found);
   }
   else if (known.size() == MAX_KNOWN)
      known.erase(known.begin());
   entry.retry = now + entry.delay;
   known.push_back(std::move(entry));
   refused = true;
}

void Refusals::Accept(const Request& request)
{
   allowed = true;
   if (const auto found = std::ranges::find(known, request, &Known::request); found != known.end())
   {
      known.erase(found);
      refused = false;
   }
}

void Refusals::EndFrame(Time now, bool another_runs)
{
   if (allowed || (refused && !known.back().Holds(now, another_runs)))
      refused = false;
   allowed = false;
}
} // namespace Luma::Effects::SR::Vulkan
