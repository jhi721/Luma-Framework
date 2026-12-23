#include "Trace/DevValues.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <variant>

#include "Log/Log.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Trace/Trace.hpp"

namespace Luma {
namespace Trace {
namespace {
using ReadFunction = double (*)();

struct Entry
{
   std::string name;
   std::variant<const uint32_t*, const std::atomic<uint32_t>*, ReadFunction> source;
};

// Watches' lock can be held around it. No other lock is taken inside it.
std::mutex mutex;
std::vector<Entry> registered;

void Register(Entry entry)
{
   std::scoped_lock lock(mutex);
   if (std::ranges::find(registered, entry.name, &Entry::name) != registered.end())
   {
      Log::Error("Trace: the dev value '{}' is registered already", entry.name);
      return;
   }
   registered.push_back(std::move(entry));
}

double Read(const Entry& entry)
{
   if (const auto* counter = std::get_if<const uint32_t*>(&entry.source))
      return double(**counter);
   if (const auto* counter = std::get_if<const std::atomic<uint32_t>*>(&entry.source))
      return double((*counter)->load(std::memory_order_relaxed));
   return std::get<ReadFunction>(entry.source)();
}

std::vector<Entry> CopyRegistered()
{
   std::scoped_lock lock(mutex);
   return registered;
}
} // namespace

void RegisterCounter(std::string_view name, const uint32_t* value)
{
   Register({std::string(name), value});
}

void RegisterCounter(std::string_view name, const std::atomic<uint32_t>* value)
{
   Register({std::string(name), value});
}

void RegisterValue(std::string_view name, double (*read)())
{
   Register({std::string(name), read});
}

namespace DevValues {
std::vector<Registered> GetRegistered()
{
   std::vector<Registered> values;
   for (const Entry& entry : CopyRegistered())
      values.push_back({entry.name, !std::holds_alternative<ReadFunction>(entry.source), Trace::Read(entry)});
   return values;
}

bool IsListed(const Settings::Setting& setting)
{
   return Settings::IsVisibleInBuild(setting.visibility) && setting.kind != Settings::Kind::Define && setting.kind != Settings::Kind::Recipe &&
      (std::holds_alternative<bool>(setting.default_value) || std::holds_alternative<int32_t>(setting.default_value) || std::holds_alternative<float>(setting.default_value));
}

std::optional<double> Read(std::string_view name)
{
   std::optional<Entry> entry;
   {
      std::scoped_lock lock(mutex);
      if (const auto it = std::ranges::find(registered, name, &Entry::name); it != registered.end())
         entry = *it;
   }
   if (entry)
      return Trace::Read(*entry);
   const Settings::Setting* setting = Settings::Find(name);
   const std::optional<Settings::Value> value = setting && IsListed(*setting) ? Settings::GetValue(name) : std::nullopt;
   if (!value)
      return std::nullopt;
   if (const bool* toggle = std::get_if<bool>(&*value))
      return *toggle ? 1.0 : 0.0;
   if (const int32_t* number = std::get_if<int32_t>(&*value))
      return double(*number);
   return double(std::get<float>(*value));
}
} // namespace DevValues
} // namespace Trace
} // namespace Luma
#endif
