#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Log/Log.hpp"

// What becomes of a provider that can't run what the game draws: the next one in the order runs instead (ResolveActiveProvider), and the saved
// choice stays. It isn't asked for the same again every frame, nor given up until the restart. All graphics APIs share this, and only say why
// a draw failed. A device that is lost is no refusal, the game makes another one.
namespace Luma::Effects::SR {
// Why a draw couldn't run
struct Refusal
{
   std::string reason;
   // The next frame may do better without a change of the game's: too little memory, an error of the driver, or one that doesn't say more.
   // Otherwise the provider can't take the draw's settings or images, or isn't fit for them.
   bool can_heal = false;
};

// For the reasons
inline std::string FormatSizes(const SettingsData& settings)
{
   return std::format("{}x{} to {}x{}", settings.render_width, settings.render_height, settings.output_width, settings.output_height);
}

// Of one provider on one device, or of the draw itself whoever runs it. `Request`: what a draw can be refused for.
template <typename Request>
class Refusals
{
public:
   using Time = std::chrono::steady_clock::time_point;
   // Before it's asked again, doubled each time
   static constexpr std::chrono::seconds FIRST_DELAY{30}, LAST_DELAY{1800};
   // The draws in a row that fail with what can heal, until it's a refusal
   static constexpr uint32_t MAX_TRIES = 3;
   static constexpr size_t MAX_KNOWN = 16; // Of the draws a game alternates between

   // At a draw. While another one runs, making a provider would be a hitch for nothing: it's only asked for what it didn't refuse yet, and not
   // before the delay either, or a game that changes something every frame would have it made every frame.
   bool CanAsk(const Request& request, Time now, bool another_runs)
   {
      const auto found = std::ranges::find(known, request, &Known::request);
      if (found == known.end())
      {
         const bool can_ask = now >= retry || (!another_runs && known.size() < MAX_KNOWN);
         refused |= !can_ask;
         return can_ask;
      }
      if (!another_runs && now >= retry)
         return true;
      std::rotate(found, found + 1, known.end());
      reason = known.back().reason;
      refused = true;
      return false;
   }

   // Whether it's refused from now on. False while it's worth another try, which it only gets when no other one runs.
   bool Refuse(const Request& request, Refusal refusal, Time now, bool another_runs)
   {
      if (refusal.can_heal && !another_runs && ++tries < MAX_TRIES)
         return false;
      std::erase_if(known, [&](const Known& entry) { return entry.request == request; });
      if (known.size() == MAX_KNOWN)
         known.erase(known.begin());
      reason = refusal.reason;
      known.push_back({request, std::move(refusal.reason)});
      Postpone(now);
      delay = std::min(delay * 2, LAST_DELAY);
      refused = true;
      return true;
   }

   void Accept(const Request& request)
   {
      allowed = true;
      tries = 0;
      std::erase_if(known, [&](const Known& entry) { return entry.request == request; });
      // Not while the game also draws what it refuses: two providers would take turns every time the delay ends
      if (known.empty())
         delay = FIRST_DELAY;
   }

   // A draw of the frame isn't refused: the provider can run
   void Allow() { allowed = true; }

   // It's asked, and answers later
   void Postpone(Time now) { retry = now + delay; }

   // The user or the output changed: all of it can be asked again at once. The reason stays until a draw works, or no other one runs.
   void Forget()
   {
      known.clear();
      delay = FIRST_DELAY;
      retry = {};
      tries = 0;
   }

   // At the present, before the next frame's provider is chosen
   void EndFrame(Time now, bool another_runs)
   {
      if (allowed || (refused && !another_runs && now >= retry))
         refused = false;
      allowed = false;
   }

   bool IsRefused() const { return refused; }

   // Why it can't run what the game draws, empty when it can
   std::string GetReason() const { return refused ? reason : std::string(); }

   uint32_t GetRetrySeconds(Time now) const { return refused && now < retry ? uint32_t(std::chrono::ceil<std::chrono::seconds>(retry - now).count()) : 0; }

private:
   struct Known
   {
      Request request;
      std::string reason;
   };

   std::vector<Known> known; // The one met last is at the back
   std::string reason;
   std::chrono::seconds delay = FIRST_DELAY;
   Time retry;
   uint32_t tries = 0;
   bool refused = false;
   bool allowed = false;
};

enum class Purpose : uint8_t
{
   Draw,
   Try, // Another provider draws if this one can't
   Ask, // Another provider draws after this one, over what it wrote: it only answers later (a helper process)
};

struct Attempt
{
   bool drew = false;
   std::optional<Refusal> refusal; // None while something isn't ready yet, which isn't a failure
   bool is_provider = true; // The refusal is the provider's. Otherwise no other one could draw either.
};

// Of one device
template <typename Request>
class Fallback
{
public:
   using Time = typename Refusals<Request>::Time;

   explicit Fallback(std::string_view api) : api(api) {}

   // `run` draws with the active provider of the record it's given: Attempt(Record&, Purpose). `answers_later`: bool(Type), of the providers whose
   // draw may still be refused after it (Refuse, or Accept then).
   template <typename Run, typename AnswersLater>
   bool Draw(Record& record, const Request& request, Time now, AnswersLater&& answers_later, Run&& run)
   {
      if (!draw.CanAsk(request, now, false))
         return false;
      const Type active = record.active_provider;
      if (active == Type::None)
      {
         // The next present may pick one
         draw.Allow();
         for (Refusals<Request>& refusals : providers)
         {
            if (refusals.CanAsk(request, now, false))
               refusals.Allow();
         }
         return false;
      }
      const bool can_ask = providers[size_t(active)].CanAsk(request, now, false);
      if (const Type wanted = FindWanted(record, request, now); wanted != Type::None && TryWanted(record, wanted, request, now, answers_later(wanted), run))
         return true;
      if (!can_ask)
         return false;
      const Attempt attempt = run(record, Purpose::Draw);
      if (attempt.drew && !answers_later(active))
         Accept(active, request);
      if (!attempt.refusal || attempt.is_provider)
         draw.Accept(request);
      if (attempt.refusal)
         Refuse(record, attempt.is_provider ? active : Type::None, request, *attempt.refusal, now);
      return attempt.drew;
   }

   // The first one the user would rather have that can be asked for the draw, if a helper process has to prepare it before: `is_in_helper`, bool(Type).
   // While none runs, a provider that refused other draws is asked for this one again. Otherwise the one the helper has ready would keep it until that provider's delay ends.
   template <typename IsInHelper>
   Type FindToPrepare(const Record& record, const Request& request, Time now, IsInHelper&& is_in_helper)
   {
      if (!draw.CanAsk(request, now, false))
         return Type::None;
      const Type next = GetWantedType(selection.provider, record.capabilities);
      const bool another_runs = record.active_provider != Type::None;
      for (const Type type : GetProviderOrder(selection.provider, record.capabilities))
      {
         if (type != Type::None && (type == next || !another_runs || is_in_helper(type)) && providers[size_t(type)].CanAsk(request, now, another_runs && type != next))
            return is_in_helper(type) ? type : Type::None;
      }
      return Type::None;
   }

   // What the helper process said of that one: whether it can draw this now, or why it can't
   template <typename IsInHelper>
   void OnPrepared(Record& record, Type type, const Request& request, const std::expected<bool, Refusal>& ready, Time now, IsInHelper&& is_in_helper)
   {
      // The helper has one at a time, and its textures are for one draw's sizes
      for (size_t i = 0; i < TYPE_COUNT; i++)
         record.capabilities[i].prepared = !is_in_helper(Type(i));
      Capabilities& capabilities = record.capabilities[size_t(type)];
      capabilities.prepared = ready.value_or(false);
      if (!ready)
      {
         Refuse(record, type, request, ready.error(), now);
         capabilities.refusal = ready.error().reason;
      }
      else if (*ready && !capabilities.refusal.empty())
      {
         // It refused other draws. The helper has drawn this one with it, into its own textures.
         Accept(type, request);
         capabilities.refusal.clear();
      }
   }

   void Accept(Type type, const Request& request) { providers[size_t(type)].Accept(request); }

   // By `type`, or by the draw itself without one. Each is logged once.
   void Refuse(Record& record, Type type, const Request& request, const Refusal& refusal, Time now)
   {
      const bool another_runs = type != Type::None && record.active_provider != Type::None && record.active_provider != type;
      if (!another_runs)
         record.force_reset = true; // The history misses a frame
      if (!(type == Type::None ? draw : providers[size_t(type)]).Refuse(request, refusal, now, another_runs))
         return;
      std::string text = type == Type::None ? std::format("{}: super resolution doesn't run, {}", api, refusal.reason)
                                            : std::format("{}: super resolution doesn't run with {}, {}", api, GetTypeName(type), refusal.reason);
      if (std::ranges::contains(reported, text))
         return;
      Log::Error("{}", text);
      reported.push_back(std::move(text));
   }

   // At the present, before the next frame's provider is chosen: what is refused, for ResolveActiveProvider and the user
   void Update(Record& record, Math::uint2 new_output, const Selection& new_selection, Time now)
   {
      const bool is_other_provider = selection.provider != new_selection.provider;
      if (std::exchange(selection, new_selection) != new_selection | std::exchange(output, new_output) != new_output)
      {
         std::ranges::for_each(providers, &Refusals<Request>::Forget);
         draw.Forget();
      }
      // The user picked: a switch as any other, which the game's module sees before it prepares the draw
      if (is_other_provider)
         std::ranges::for_each(providers, &Refusals<Request>::Allow);
      const Type active = record.active_provider;
      draw.EndFrame(now, false);
      for (size_t i = 0; i < TYPE_COUNT; i++)
      {
         providers[i].EndFrame(now, active != Type::None && active != Type(i));
         const Refusals<Request>& refusals = draw.IsRefused() ? draw : providers[i];
         record.capabilities[i].refusal = refusals.GetReason();
         record.capabilities[i].retry_seconds = refusals.GetRetrySeconds(now);
      }
   }

private:
   // The first one the user would rather have than the active one, which refused other draws than this
   Type FindWanted(const Record& record, const Request& request, Time now)
   {
      // It's the game's as soon as it's prepared, whoever stands in for it
      const Type next = GetWantedType(selection.provider, record.capabilities);
      Type wanted = Type::None;
      bool is_before = true;
      for (const Type type : GetProviderOrder(selection.provider, record.capabilities))
      {
         if (type == Type::None)
            break;
         if (type == record.active_provider)
         {
            is_before = false;
            continue;
         }
         Refusals<Request>& refusals = providers[size_t(type)];
         if (!refusals.CanAsk(request, now, type != next))
            continue;
         if (!is_before)
            refusals.Allow();
         else if (wanted == Type::None && refusals.IsRefused() && record.capabilities[size_t(type)].prepared)
            wanted = type;
      }
      return wanted;
   }

   // Whether it took over, with its first draw recorded. Otherwise the active one still draws, its history as it was.
   template <typename Run>
   bool TryWanted(Record& record, Type wanted, const Request& request, Time now, bool answers_later, Run&& run)
   {
      Record next = record;
      next.active_provider = wanted;
      next.force_reset = true;
      next.capabilities[size_t(wanted)].refusal.clear();
      const Attempt attempt = run(next, answers_later ? Purpose::Ask : Purpose::Try);
      if (attempt.refusal)
         Refuse(record, wanted, request, *attempt.refusal, now);
      else if (attempt.drew && answers_later)
         providers[size_t(wanted)].Postpone(now); // Its answer gives it the frames after
      if (attempt.refusal || !attempt.drew || answers_later)
         return false;
      Accept(wanted, request);
      draw.Accept(request);
      record = std::move(next);
      return true;
   }

   std::string_view api;
   std::array<Refusals<Request>, TYPE_COUNT> providers;
   Refusals<Request> draw; // For what no provider can help
   // At the last present
   Math::uint2 output;
   Selection selection;
   std::vector<std::string> reported; // The refusals already logged
};
} // namespace Luma::Effects::SR
