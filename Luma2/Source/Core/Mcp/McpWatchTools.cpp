#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <expected>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <variant>
#include <vector>

#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Trace/DevValues.hpp"
#include "Trace/Watches.hpp"
#include "Utils/Json.hpp"

namespace Luma {
namespace Mcp {
// In a named namespace: glaze can't reflect types with internal linkage
namespace Replies {
// JSON has no NaN nor infinity: they're "nan", "inf" and "-inf"
using Number = std::variant<double, std::string>;

struct WatchSample
{
   std::optional<Number> value;
   std::optional<std::string> hex_dwords; // Of a constant buffer
};

struct WatchEvent
{
   uint64_t frame = 0;
   std::string time;
   std::string kind; // enter, leave, changed
   std::optional<Number> value;
   std::optional<std::string> hex_dwords;
   std::optional<std::map<std::string, Number>> record;
};

struct Watch
{
   std::string name;
   std::string source;
   std::string condition;
   std::optional<std::string> value_name;
   std::optional<std::string> hash;
   std::optional<uint32_t> offset;
   uint32_t frames_watched = 0;
   uint32_t frames_sampled = 0;
   uint32_t frames_missed = 0;
   uint64_t event_count = 0;
   std::optional<std::string> last_error;
   std::optional<uint64_t> trace_frame;
   std::optional<WatchSample> last;
   std::optional<std::vector<Number>> lowest;
   std::optional<std::vector<Number>> highest;
   std::vector<WatchEvent> events;
};

struct WatchRead
{
   bool ok = true;
   uint64_t frame = 0;
   std::vector<Watch> watches;
   std::vector<std::string> ignored_args;
};

struct WatchClear
{
   bool ok = true;
   uint32_t cleared = 0;
   std::vector<std::string> ignored_args;
};

struct WatchSet
{
   bool ok = true;
   std::string set;
   uint64_t frame = 0;
   std::optional<bool> live_pipeline; // False: the shader isn't loaded yet, or a typo
   std::vector<std::string> ignored_args;
};
} // namespace Replies

namespace {
using Trace::Watches::Condition;
using Trace::Watches::Source;

constexpr std::array<std::string_view, 3> SOURCES = {"draws", "value", "cbuffer"};
constexpr std::array<std::string_view, 3> CONDITIONS = {"changed", "nonfinite", "outside"};
constexpr size_t MAX_RECORDED = 16;
constexpr uint32_t MAX_CBUFFER_VALUES = 4096 * 4;

Replies::Number ToNumber(double value)
{
   if (std::isfinite(value))
      return value;
   return std::string(std::isnan(value) ? "nan" : value < 0.0 ? "-inf"
                                                              : "inf");
}

std::vector<Replies::Number> ToNumbers(const std::vector<double>& values)
{
   std::vector<Replies::Number> numbers;
   for (const double value : values)
      numbers.push_back(ToNumber(value));
   return numbers;
}

template <typename Reply>
void WriteSample(Reply& reply, const Trace::Watches::Sample& sample)
{
   if (sample.dwords.empty())
   {
      reply.value = ToNumber(sample.values.front());
      return;
   }
   std::string& hex = reply.hex_dwords.emplace();
   for (const uint32_t dword : sample.dwords)
      hex += std::format("{:08X}", dword);
}

Replies::Watch ToReply(const Trace::Watches::State& state, size_t max_events)
{
   const Trace::Watches::Definition& definition = state.definition;
   Replies::Watch reply = {.name = definition.name,
      .source = std::string(SOURCES[size_t(definition.source)]),
      .condition = std::string(CONDITIONS[size_t(definition.condition)]),
      .frames_watched = state.frames_watched,
      .frames_sampled = state.frames_sampled,
      .frames_missed = state.frames_missed,
      .event_count = state.event_count};
   if (definition.source == Source::Value)
      reply.value_name = definition.value_name;
   else
      reply.hash = FormatHash(definition.hash);
   if (definition.source == Source::ConstantBuffer)
      reply.offset = definition.offset;
   if (!state.error.empty())
      reply.last_error = state.error;
   if (state.trace_frame != 0)
      reply.trace_frame = state.trace_frame;
   if (state.last)
   {
      WriteSample(reply.last.emplace(), *state.last);
      reply.lowest = ToNumbers(state.lowest);
      reply.highest = ToNumbers(state.highest);
   }
   for (const Trace::Watches::Event& event : state.events | std::views::drop(state.events.size() - std::min(state.events.size(), max_events)))
   {
      Replies::WatchEvent& entry = reply.events.emplace_back();
      entry.frame = event.frame;
      entry.time = event.time;
      entry.kind = event.kind;
      WriteSample(entry, event.sample);
      if (event.recorded.empty())
         continue;
      entry.record.emplace();
      for (const auto& [name, value] : event.recorded)
         entry.record->emplace(name, ToNumber(value));
   }
   return reply;
}

std::optional<std::string> GetText(const Request& request, std::string_view key)
{
   const auto it = request.args.find(key);
   return it != request.args.end() ? std::optional(it->second) : std::nullopt;
}

std::expected<std::optional<double>, std::string> GetLimit(const Request& request, std::string_view key)
{
   const std::optional<std::string> text = GetText(request, key);
   if (!text)
      return std::nullopt;
   double value = 0.0;
   const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), value);
   if (error != std::errc() || end != text->data() + text->size())
      return std::unexpected(std::format("'{}' isn't a number", *text));
   return value;
}

std::expected<Trace::Watches::Definition, std::string> ParseDefinition(const Request& request, std::string name)
{
   Trace::Watches::Definition definition = {.name = std::move(name)};
   const auto source = std::ranges::find(SOURCES, GetText(request, "source").value_or(std::string()));
   const auto condition = std::ranges::find(CONDITIONS, GetText(request, "condition").value_or("changed"));
   if (source == SOURCES.end() || condition == CONDITIONS.end())
      return std::unexpected("'source' must be draws, value or cbuffer, and 'condition' changed, nonfinite or outside");
   definition.source = Source(source - SOURCES.begin());
   definition.condition = Condition(condition - CONDITIONS.begin());
   definition.trace_on_hit = GetBool(request, "trace_on_hit");
   if (definition.condition == Condition::Outside)
   {
      const std::expected<std::optional<double>, std::string> min = GetLimit(request, "min");
      const std::expected<std::optional<double>, std::string> max = GetLimit(request, "max");
      if (!min || !max)
         return std::unexpected(!min ? min.error() : max.error());
      if (!*min && !*max)
         return std::unexpected("condition=outside needs 'min', 'max' or both");
      definition.min = min->value_or(definition.min);
      definition.max = max->value_or(definition.max);
   }
   if (const std::optional<std::string> record = GetText(request, "record"))
   {
      for (const auto part : std::views::split(*record, ','))
      {
         const std::string& recorded = definition.record.emplace_back(part.begin(), part.end());
         if (!Trace::DevValues::Read(recorded) || definition.record.size() > MAX_RECORDED)
            return std::unexpected(std::format("'record' takes up to {} numeric dev values, and '{}' isn't one or is one too many (see luma_dev_values)", MAX_RECORDED, recorded));
      }
   }
   if (definition.source == Source::Value)
   {
      definition.value_name = GetText(request, "value").value_or(std::string());
      if (!Trace::DevValues::Read(definition.value_name))
         return std::unexpected("source=value needs 'value', the name of a toggle, float, int or counter of luma_dev_values");
      return definition;
   }
   const std::optional<uint32_t> hash = GetHash(request);
   if (!hash)
      return std::unexpected("source=draws and source=cbuffer need the 'hash' of the shader");
   definition.hash = *hash;
   if (definition.source == Source::ConstantBuffer)
   {
      definition.instance = GetNumber(request, "instance", 0, 0, INT32_MAX);
      // Slots are registers on both APIs
      definition.slot = GetNumber(request, request.args.contains("register") ? "register" : "slot", 0, 0, UINT32_MAX);
      definition.space = GetNumber(request, "space", 0, 0, UINT32_MAX);
      definition.offset = GetNumber(request, "offset", 0, 0, MAX_CBUFFER_VALUES - 1);
      definition.count = GetNumber(request, "count", 4, 1, Trace::Watches::MAX_VALUES);
   }
   return definition;
}
} // namespace

namespace Tools {
std::string Watch(const Request& request)
{
   const std::string action = GetText(request, "action").value_or("read");
   const std::optional<std::string> name = GetText(request, "name");
   std::vector<std::string> ignored = GetIgnoredArgs(request, {"action", "name", "source", "condition", "hash", "value", "slot", "register", "space", "instance", "offset", "count", "min", "max", "record", "trace_on_hit", "limit"});
   std::vector<Trace::Watches::State> states = Trace::Watches::GetAll();
   if (name && action != "set" && std::ranges::none_of(states, [&](const Trace::Watches::State& state) { return state.definition.name == *name; }))
      return Error(std::format("there's no watch '{}'", *name));
   if (action == "clear")
      return Utils::Json::Write(Replies::WatchClear{.cleared = Trace::Watches::Clear(name), .ignored_args = std::move(ignored)});
   if (action == "read")
   {
      const size_t limit = GetNumber(request, "limit", 32, 0, uint32_t(Trace::Watches::MAX_EVENTS));
      Replies::WatchRead reply = {.frame = Shaders::GetFrame(), .ignored_args = std::move(ignored)};
      for (const Trace::Watches::State& state : states)
      {
         if (!name || state.definition.name == *name)
            reply.watches.push_back(ToReply(state, limit));
      }
      return Utils::Json::Write(reply);
   }
   if (action != "set" || !name || name->empty())
      return Error("'action' must be set (with a 'name'), read or clear");
   std::expected<Trace::Watches::Definition, std::string> definition = ParseDefinition(request, *name);
   if (!definition)
      return Error(std::move(definition.error()));
   Replies::WatchSet reply = {.set = *name, .frame = Shaders::GetFrame(), .ignored_args = std::move(ignored)};
   if (definition->source != Source::Value)
   {
      const Shaders::Database::Shader* shader = Shaders::Database::Find(definition->hash);
      reply.live_pipeline = shader && shader->objects;
   }
   if (const std::expected<void, std::string> set = Trace::Watches::Set(std::move(*definition)); !set)
      return Error(set.error());
   return Utils::Json::Write(reply);
}
} // namespace Tools
} // namespace Mcp
} // namespace Luma
#endif
