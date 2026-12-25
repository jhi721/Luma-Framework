#include "Effects/SuperResolution/SuperResolutionFallback.hpp"

namespace Luma::Effects::SR {
namespace {
// Auto prefers DLSS, then FSR 4 (AMD), XeSS (Intel), FSR 3, and Luma TAA when none of them works
constexpr std::array<Type, TYPE_COUNT> AUTO_ORDER = {Type::Dlss, Type::Fsr4, Type::XeSS, Type::Fsr3, Type::LumaTaa};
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
   const Type type = GetProviderOrder(info.provider, info.backends)[0];
   if (type == Type::None || type == info.active_provider || info.backends[size_t(type)].refusal.empty())
      return {};
   return std::format("{} doesn't run: {}", GetTypeName(type), info.backends[size_t(type)].refusal);
}

std::string GetRetry(const RuntimeInfo& info)
{
   if (GetRefusal(info).empty())
      return {};
   const uint32_t seconds = info.backends[size_t(GetProviderOrder(info.provider, info.backends)[0])].retry_seconds;
   if (info.active_provider == Type::None)
      return std::format("in {} s, or when the game draws something else", seconds);
   return std::format("when a setting or the output resolution changes, or {}what the game draws", seconds ? std::format("after {} s ", seconds) : "");
}
} // namespace Luma::Effects::SR
