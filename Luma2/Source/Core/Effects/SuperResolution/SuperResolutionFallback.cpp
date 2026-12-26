#include "Effects/SuperResolution/SuperResolutionFallback.hpp"

namespace Luma::Effects::SR {
namespace {
// Auto prefers DLSS, then FSR 4 (AMD), XeSS (Intel), FSR 3, and Luma TAA when none of them works
constexpr std::array<Type, TYPE_COUNT> AUTO_ORDER = {Type::Dlss, Type::Fsr4, Type::XeSS, Type::Fsr3, Type::LumaTaa};

// The provider the user would have, if it refused and so isn't the active one. None otherwise.
Type GetRefused(const RuntimeInfo& info)
{
   const Type type = GetProviderOrder(info.provider, info.backends)[0];
   return type == info.active_provider || info.backends[size_t(type)].refusal.empty() ? Type::None : type;
}
} // namespace

std::array<Type, TYPE_COUNT> GetProviderOrder(Provider provider, const std::array<Capabilities, TYPE_COUNT>& backends)
{
   std::array<Type, TYPE_COUNT> order;
   order.fill(Type::None);
   if (provider == Provider::None)
      return order;
   size_t count = 0;
   for (const Type type : AUTO_ORDER)
   {
      if (MatchesProvider(provider, type) && backends[size_t(type)].supported)
         order[count++] = type;
   }
   for (const Type type : AUTO_ORDER)
   {
      const Capabilities& cap = backends[size_t(type)];
      if (cap.supported && cap.auto_selectable && order[0] != type)
         order[count++] = type;
   }
   return order;
}

Type GetWantedType(Provider provider, const std::array<Capabilities, TYPE_COUNT>& backends)
{
   // A selection that isn't supported, that failed, or that refuses what the game draws falls back to Auto
   for (const Type type : GetProviderOrder(provider, backends))
   {
      if (type != Type::None && backends[size_t(type)].refusal.empty())
         return type;
   }
   return Type::None;
}

Type ResolveActiveProvider(Provider provider, const std::array<Capabilities, TYPE_COUNT>& backends)
{
   const Type wanted = GetWantedType(provider, backends);
   if (wanted == Type::None || backends[size_t(wanted)].prepared)
      return wanted;
   const Capabilities& stand_in = backends[size_t(Type::LumaTaa)];
   return stand_in.supported && stand_in.refusal.empty() ? Type::LumaTaa : Type::None;
}

Type GetAutoProvider(const std::array<Capabilities, TYPE_COUNT>& backends)
{
   return GetWantedType(Provider::Auto, backends);
}

std::string GetRefusal(const RuntimeInfo& info)
{
   for (const Type picked : AUTO_ORDER)
   {
      const Capabilities& cap = info.backends[size_t(picked)];
      if (MatchesProvider(info.provider, picked) && !cap.supported && (cap.initialized || !cap.refusal.empty()))
         return std::format("{} isn't available{}", GetTypeName(picked), cap.refusal.empty() ? std::format(" (see {})", GetLogName(picked)) : ": " + cap.refusal);
   }
   const Type type = GetRefused(info);
   if (type == Type::None)
      return {};
   return std::format("{} doesn't run: {}", GetTypeName(type), info.backends[size_t(type)].refusal);
}

std::string GetRetry(const RuntimeInfo& info)
{
   const Type type = GetRefused(info);
   // Nor for one that isn't available at all
   if (type == Type::None || (info.provider != Provider::Auto && !MatchesProvider(info.provider, type)))
      return {};
   const uint32_t seconds = info.backends[size_t(type)].retry_seconds;
   if (info.active_provider == Type::None)
      return std::format("in {} s, or when the game draws something else", seconds);
   if (!info.backends[size_t(type)].can_try)
      return "when you pick it again after another one";
   return std::format("when a setting or the output resolution changes, or {}what the game draws", seconds ? std::format("after {} s ", seconds) : "");
}
} // namespace Luma::Effects::SR
