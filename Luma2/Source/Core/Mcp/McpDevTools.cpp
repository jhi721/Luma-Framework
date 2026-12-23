#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "Resources/ResourceKeys.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Trace/DevValues.hpp"
#include "Utils/Json.hpp"

namespace Luma {
namespace Mcp {
// In a named namespace: glaze can't reflect types with internal linkage
namespace Replies {
struct DevValue
{
   std::string name;
   std::string kind; // toggle, float, int, counter, or value: a state the game's code reports, read only as a counter
   Utils::Json::Value value;
   std::optional<double> min;
   std::optional<double> max;
   // Settings: who registered it (Game, Luma, Development), and an enum's labels by value
   std::optional<std::string> group;
   std::optional<std::vector<std::string>> options;
   std::optional<std::vector<int32_t>> disabled_values; // An enum's options that can't be picked now
   std::optional<bool> may_need_restart; // Some of its changes wait for the next launch
   std::optional<std::string> disabled_reason; // It can't be changed now
};

struct DevValues
{
   bool ok = true;
   std::vector<DevValue> values;
   std::vector<std::string> ignored_args;
};

struct SetDevValue
{
   bool ok = true;
   std::string name;
   double value = 0.0;
   bool restart_pending = false;
   std::vector<std::string> ignored_args;
};
} // namespace Replies

namespace {
double ToNumber(const Settings::Value& value)
{
   if (const bool* toggle = std::get_if<bool>(&value))
      return *toggle ? 1.0 : 0.0;
   if (const int32_t* number = std::get_if<int32_t>(&value))
      return *number;
   return std::get<float>(value);
}

Replies::DevValue Describe(const Settings::Setting& setting, const Settings::Value& value)
{
   Replies::DevValue reply = {.name = std::string(setting.key), .group = std::string(Settings::GetKindName(setting.kind))};
   if (const bool* toggle = std::get_if<bool>(&value))
   {
      reply.kind = "toggle";
      reply.value.data = *toggle;
   }
   else if (const int32_t* number = std::get_if<int32_t>(&value))
   {
      reply.kind = "int";
      reply.value.data = int64_t(*number);
   }
   else
   {
      reply.kind = "float";
      reply.value.data = double(std::get<float>(value));
   }
   if (setting.range)
   {
      reply.min = ToNumber(setting.range->min);
      reply.max = ToNumber(setting.range->max);
   }
   else if (!setting.enum_labels.empty())
   {
      reply.min = 0.0;
      reply.max = double(setting.enum_labels.size() - 1);
   }
   if (!setting.enum_labels.empty())
   {
      reply.options.emplace(setting.enum_labels.begin(), setting.enum_labels.end());
      std::vector<int32_t> disabled;
      for (int32_t option = 0; option < int32_t(setting.enum_labels.size()); option++)
      {
         if (Settings::Compatibility::GetDisabledReason(setting.key, option))
            disabled.push_back(option);
      }
      if (!disabled.empty())
         reply.disabled_values = std::move(disabled);
   }
   if (setting.requires_restart)
      reply.may_need_restart = true;
   reply.disabled_reason = Settings::Compatibility::GetDisabledReason(setting.key);
   return reply;
}
} // namespace

namespace Tools {
std::string DevValues(const Request& request)
{
   Replies::DevValues reply;
   reply.ignored_args = GetIgnoredArgs(request, {"filter"});
   const auto argument = request.args.find("filter");
   const std::string_view filter = argument != request.args.end() ? std::string_view(argument->second) : std::string_view();
   Settings::ForEach([&](const Settings::Setting& setting, const Settings::Value& value) {
      if (Trace::DevValues::IsListed(setting) && setting.key.contains(filter))
         reply.values.push_back(Describe(setting, value));
   });
   for (const Trace::DevValues::Registered& registered : Trace::DevValues::GetRegistered())
   {
      if (!registered.name.contains(filter))
         continue;
      Replies::DevValue& entry = reply.values.emplace_back();
      entry.name = registered.name;
      entry.kind = registered.counter ? "counter" : "value";
      if (registered.counter)
         entry.value.data = int64_t(registered.value);
      else
         entry.value.data = registered.value;
   }
   return Utils::Json::Write(reply);
}

// Through the setting, so it's saved like the overlay's. `index` is one of the ten dev sliders.
std::string SetDevValue(const Request& request)
{
   std::string name;
   if (const auto argument = request.args.find("name"); argument != request.args.end())
      name = argument->second;
   else if (const uint32_t index = GetNumber(request, "index", 0, 0, uint32_t(Resources::Keys::DEV_SETTINGS.size())); index != 0)
      name = Resources::Keys::DEV_SETTINGS[index - 1].key;
   const auto text = request.args.find("value");
   if (name.empty() || text == request.args.end())
      return Error("pass 'name' (see luma_dev_values), or a dev slider's 'index' (1 to 10), and 'value'");
   const Settings::Setting* setting = Settings::Find(name);
   if (!setting || !Trace::DevValues::IsListed(*setting))
      return Error(Trace::DevValues::Read(name) ? std::format("'{}' is read only", name) : std::format("unknown dev value '{}' (see luma_dev_values)", name));
   // Strict: a typo must not silently become another value
   const std::optional<Settings::Value> value = Settings::Parse(*setting, text->second);
   if (!value)
      return Error(std::format("'{}' isn't a {} value", text->second, Settings::GetTypeName(*setting)));
   if (setting->range && setting->range->clamp && Settings::Clamp(*setting, *value) != *value)
      return Error(std::format("{} takes {} to {}", name, ToNumber(setting->range->min), ToNumber(setting->range->max)));
   if (const std::optional<std::string> reason = Settings::Compatibility::GetDisabledReason(setting->key))
      return Error(std::format("'{}' can't be changed now: {}", name, *reason));
   if (const int32_t* option = std::get_if<int32_t>(&*value); option && !setting->enum_labels.empty())
   {
      if (*option < 0 || size_t(*option) >= setting->enum_labels.size())
         return Error(std::format("{} takes 0 to {}", name, setting->enum_labels.size() - 1));
      if (const std::optional<std::string> reason = Settings::Compatibility::GetDisabledReason(setting->key, *option))
         return Error(std::format("'{}' can't be {} now: {}", name, text->second, *reason));
   }
   Settings::Set(setting->key, *value);
   Replies::SetDevValue reply;
   reply.name = name;
   reply.value = ToNumber(*Settings::GetValue(setting->key));
   reply.restart_pending = Settings::IsRestartPending(*setting);
   reply.ignored_args = GetIgnoredArgs(request, {"name", "index", "value"});
   return Utils::Json::Write(reply);
}
} // namespace Tools
} // namespace Mcp
} // namespace Luma
#endif
