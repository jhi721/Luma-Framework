#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "Game/GameRegistry.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Trace/CbufferTracker.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Utils/Format.hpp"
#include "Utils/Json.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Mcp {
// In a named namespace: glaze can't reflect types with internal linkage
namespace Replies {
struct ReadResource
{
   bool ok = true;
   std::optional<std::string> hash;
   std::optional<std::string> luma_pass;
   std::optional<std::string> stage;
   std::optional<uint32_t> instance;
   std::string view;
   uint32_t slot = 0;
   std::optional<uint32_t> space;
   std::string path;
   std::string dimension;
   uint32_t width = 0;
   uint32_t height = 0;
   uint32_t depth = 0;
   uint32_t slices = 0;
   uint32_t mip = 0;
   uint32_t mips = 0;
   uint32_t samples = 1;
   std::string format;
   uint32_t format_id = 0;
   std::string view_format;
   uint32_t view_format_id = 0;
   uint32_t row_pitch = 0;
   uint32_t rows = 0;
   bool block_compressed = false;
   std::string resource;
   bool mirrored = false;
   std::optional<std::string> note;
   std::vector<std::string> ignored_args;
};

// One read of a pass: a texture as luma_read_resource's, a constant buffer as luma_read_cbuffer's, or its error
struct PassRead
{
   std::string read;
   std::optional<std::string> path;
   std::optional<std::string> dimension;
   std::optional<uint32_t> width;
   std::optional<uint32_t> height;
   std::optional<uint32_t> depth;
   std::optional<uint32_t> slices;
   std::optional<uint32_t> mip;
   std::optional<uint32_t> mips;
   std::optional<uint32_t> samples;
   std::optional<std::string> format;
   std::optional<uint32_t> format_id;
   std::optional<std::string> view_format;
   std::optional<uint32_t> view_format_id;
   std::optional<uint32_t> row_pitch;
   std::optional<uint32_t> rows;
   std::optional<bool> block_compressed;
   std::optional<std::string> resource;
   std::optional<bool> mirrored;
   std::optional<size_t> bytes;
   std::optional<uint32_t> first_constant;
   std::optional<uint32_t> num_constants;
   std::optional<bool> bound_range_only; // hex_dwords starts at first_constant (Luma 1.0 sends the whole buffer)
   std::optional<std::string> hex_dwords;
   std::optional<std::string> error;
};

struct ReadPass
{
   bool ok = true;
   std::optional<std::string> hash;
   std::optional<std::string> luma_pass;
   std::string stage;
   uint32_t instance = 0;
   uint64_t frame = 0;
   bool same_frame = true; // The reads are copies recorded at the one call
   std::vector<PassRead> reads;
   std::vector<std::string> ignored_args;
};

struct ReadCbuffer
{
   bool ok = true;
   std::string hash;
   std::optional<std::string> luma_pass;
   std::string stage;
   uint32_t instance = 0;
   uint32_t slot = 0;
   std::optional<uint32_t> space;
   std::string resource;
   std::optional<size_t> bytes;
   std::optional<uint32_t> first_constant;
   std::optional<uint32_t> num_constants;
   std::optional<bool> bound_range_only; // hex_dwords starts at first_constant (Luma 1.0 sends the whole buffer)
   std::optional<std::string> hex_dwords;
   std::optional<std::vector<std::string>> series;
   std::optional<std::string> note;
   std::vector<std::string> ignored_args;
};
} // namespace Replies

namespace {
// The call a readback targets: by "index" from the last capture (its primary shader, and that shader's instance in the frame), or by
// "hash" and "instance" (the n-th call of that shader in a frame). A Luma pass by index: its name and its run in the frame.
struct CallTarget
{
   uint32_t hash = 0;
   ShaderStage stage = ShaderStage::Pixel;
   uint32_t instance = 0;
   std::shared_ptr<const Trace::Capture::Frame> frame;
   uint32_t index = 0;
   std::string luma_pass;
};

// What the readbacks find a Luma pass by, empty for another call: its name on Vulkan, else its primary shader's
std::string_view GetLumaPassName(const Trace::Capture::Event& event)
{
   const Trace::Capture::Shader* primary = Trace::Capture::GetPrimaryShader(event);
   if (event.type != Trace::Capture::EventType::LumaPass || !primary || primary->luma_shader.empty())
      return {};
   return Game::Registry::HasSupportedApi({Api::Vulkan}) ? event.name : primary->luma_shader;
}

// How many runs of the Luma pass `name` came before `index` in the frame
uint32_t GetLumaPassInstance(const Trace::Capture::Frame& frame, size_t index, std::string_view name)
{
   uint32_t instance = 0;
   for (size_t i = 0; i < index && i < frame.events.size(); i++)
      instance += GetLumaPassName(frame.events[i]) == name;
   return instance;
}

std::expected<CallTarget, std::string> ResolveCall(const Request& request)
{
   if (request.args.contains("index"))
   {
      const std::shared_ptr<const Trace::Capture::Frame> frame = Trace::Capture::GetLast();
      const uint32_t index = GetNumber(request, "index", UINT32_MAX, 0, UINT32_MAX);
      if (!frame || index >= frame->events.size())
         return std::unexpected(std::format("trace index {} is out of range (captured {}), run luma_trace_capture first", index, frame ? frame->events.size() : 0));
      const Trace::Capture::Event& event = frame->events[index];
      const Trace::Capture::Shader* primary = Trace::Capture::GetPrimaryShader(event);
      if (const std::string_view pass = GetLumaPassName(event); !pass.empty())
         return CallTarget{.stage = primary->stage, .instance = GetLumaPassInstance(*frame, index, pass), .frame = frame, .index = index, .luma_pass = std::string(pass)};
      if (!primary || !primary->luma_shader.empty() || !primary->hash)
         return std::unexpected(std::format("trace index {} is not a call of a game shader Luma knows, nor a Luma fullscreen pass (super resolution "
                                            "isn't read back by index)",
            index));
      if (!Shaders::Database::Find(primary->hash))
         return std::unexpected(std::format("trace index {} runs shaders Luma only lists (ray tracing), its views can't be read", index));
      return CallTarget{primary->hash, primary->stage, Trace::Capture::GetInstance(*frame, index, primary->stage, primary->hash), frame, index};
   }
   if (const std::optional<uint32_t> hash = GetHash(request))
   {
      const Shaders::Database::Shader* shader = Shaders::Database::Find(*hash);
      if (!shader || !shader->objects)
         return std::unexpected(std::format("shader {} isn't live (never created, or released)", FormatHash(*hash)));
      return CallTarget{*hash, shader->stage, GetNumber(request, "instance", 0, 0, UINT32_MAX)};
   }
   return std::unexpected("pass either 'index' (from luma_trace_list) or 'hash' (and optionally 'instance')");
}

// Where readbacks go ("out_dir" only picks a subfolder): an elevated game must not write where a non elevated client asks. Not under
// the game's Luma folder, whose roots hold sources only.
std::filesystem::path GetReadbackRoot()
{
   return std::filesystem::temp_directory_path() / "luma-mcp";
}

// Request arguments are UTF-8
std::filesystem::path Utf8Path(std::string_view utf8)
{
   return std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size());
}

// `directory` is the readback root or inside it, ".." and junctions resolved
bool IsInReadbackRoot(const std::filesystem::path& directory)
{
   std::error_code error;
   const std::filesystem::path root = std::filesystem::weakly_canonical(GetReadbackRoot(), error);
   if (error || root.empty())
      return false;
   const std::filesystem::path canonical = std::filesystem::weakly_canonical(directory, error);
   return !error && std::mismatch(root.begin(), root.end(), canonical.begin(), canonical.end()).first == root.end();
}

std::string HexDwords(std::span<const std::byte> contents)
{
   std::string hex;
   hex.reserve(contents.size() * 2);
   for (size_t offset = 0; offset + 4 <= contents.size(); offset += 4)
   {
      uint32_t value = 0;
      std::memcpy(&value, contents.data() + offset, 4);
      std::format_to(std::back_inserter(hex), "{:08X}", value);
   }
   return hex;
}

std::chrono::steady_clock::time_point GetDeadline(const Request& request)
{
   return std::chrono::steady_clock::now() + std::chrono::milliseconds(GetTimeout(request));
}

// The .bin of a readback: the process id keeps two games' apart
std::expected<std::string, std::string> WriteTexture(const std::filesystem::path& directory, std::string_view stem, const Trace::Readback::Texture& texture)
{
   const std::filesystem::path path = directory / std::format("{}_p{}_f{}.bin", stem, GetCurrentProcessId(), Shaders::GetFrame());
   std::error_code error;
   std::filesystem::create_directories(directory, error);
   std::ofstream file(path, std::ios::binary);
   file.write(reinterpret_cast<const char*>(texture.bytes.data()), std::streamsize(texture.bytes.size()));
   if (!file)
      return std::unexpected(std::format("{} couldn't be written", Utils::Strings::ToUtf8(path)));
   return Utils::Strings::ToUtf8(path);
}

template <typename Reply>
void WriteTextureFields(Reply& reply, std::string path, Trace::Readback::Texture& texture)
{
   reply.path = std::move(path);
   reply.dimension = texture.dimension;
   reply.width = texture.width;
   reply.height = texture.height;
   reply.depth = texture.depth;
   reply.slices = texture.slices;
   reply.mip = texture.mip;
   reply.mips = texture.mips;
   reply.samples = texture.samples;
   reply.format = std::string(Utils::Format::GetName(texture.format));
   reply.format_id = texture.format;
   reply.view_format = std::string(Utils::Format::GetName(texture.view_format));
   reply.view_format_id = texture.view_format;
   reply.row_pitch = texture.row_pitch;
   reply.rows = texture.rows;
   reply.block_compressed = texture.block_compressed;
   reply.resource = std::move(texture.resource);
   reply.mirrored = texture.mirrored;
}

// `call`'s passes in the readback's files: "<hash or Luma pass>_<instance>"
std::string GetStem(const CallTarget& call)
{
   return std::format("{}_{}", call.luma_pass.empty() ? std::format("{:08X}", call.hash) : call.luma_pass, call.instance);
}

// What the reads of one luma_read_pass can add up to: x86 games run out of address space
constexpr uint32_t MAX_PASS_READ_MB = sizeof(void*) == 4 ? 256 : 2048;
constexpr size_t MAX_PASS_READS = 64;

struct NamedView
{
   std::string name;
   Trace::Readback::View view;
};

// "srv:0,rtv:0,depth,cb:0", "srv:3@1" for slot 3 of space 1
std::expected<std::vector<NamedView>, std::string> ParsePassReads(const Request& request)
{
   std::vector<NamedView> reads;
   const auto argument = request.args.find("reads");
   for (const auto part : std::views::split(argument != request.args.end() ? std::string_view(argument->second) : std::string_view(), ','))
   {
      const std::string_view name(part.begin(), part.end());
      const std::string_view kind_name = name.substr(0, name.find(':'));
      const std::string_view place = kind_name.size() < name.size() ? name.substr(kind_name.size() + 1) : "0";
      const std::string_view slot_text = place.substr(0, place.find('@'));
      const std::string_view space_text = slot_text.size() < place.size() ? place.substr(slot_text.size() + 1) : "0";
      const std::optional<Trace::Readback::ViewKind> kind = Trace::Readback::ParseViewKind(kind_name);
      uint32_t slot = 0;
      uint32_t space = 0;
      const auto parse = [](std::string_view text, uint32_t& value) {
         const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
         return error == std::errc() && end == text.data() + text.size();
      };
      if (!kind || *kind == Trace::Readback::ViewKind::Swapchain || *kind == Trace::Readback::ViewKind::Registered || !parse(slot_text, slot) || !parse(space_text, space))
         return std::unexpected(std::format("'{}' isn't a read: pass rtv:<slot>, srv:<slot>, uav:<slot>, cb:<slot>, depth or stencil, and @<space> after a slot", name));
      reads.push_back({std::string(name), {.kind = *kind, .slot = slot, .space = space}});
   }
   if (reads.empty() || reads.size() > MAX_PASS_READS)
      return std::unexpected(std::format("'reads' needs 1 to {} reads", MAX_PASS_READS));
   return reads;
}
} // namespace

namespace Tools {
std::string ReadResource(const Request& request)
{
   Replies::ReadResource reply;
   reply.ignored_args = GetIgnoredArgs(request, {"index", "hash", "instance", "view", "slot", "space", "mip", "original", "replaced", "out_dir"});
   const auto view_argument = request.args.find("view");
   const std::string view_name = view_argument != request.args.end() ? view_argument->second : "rtv";
   constexpr std::string_view REGISTERED = "registered:";
   const bool registered = view_name.starts_with(REGISTERED);
   const std::optional<Trace::Readback::ViewKind> view = registered ? Trace::Readback::ViewKind::Registered : Trace::Readback::ParseViewKind(view_name);
   if (!view || *view == Trace::Readback::ViewKind::ConstantBuffer)
      return Error("'view' must be rtv, srv, uav, depth, stencil, swapchain or registered:<name> (ui isn't implemented yet)");
   if (registered && !Game::Registry::HasSupportedApi({Api::Vulkan}))
      return Error("registered:<name> is only implemented for Vulkan games: read the texture at a pass that uses it");
   std::filesystem::path directory = GetReadbackRoot();
   if (const auto out_dir = request.args.find("out_dir"); out_dir != request.args.end())
   {
      directory = Utf8Path(out_dir->second);
      if (!IsInReadbackRoot(directory))
         return Error(std::format("'out_dir' must be {} or a folder inside it", Utils::Strings::ToUtf8(GetReadbackRoot())));
   }
   const uint32_t slot = GetNumber(request, "slot", 0, 0, UINT16_MAX);
   const uint32_t space = GetNumber(request, "space", 0, 0, UINT32_MAX);
   Trace::Readback::Target target = {.views = {{.kind = *view, .slot = slot, .mip = GetNumber(request, "mip", 0, 0, 15), .space = space}}, .original = GetBool(request, "original")};
   std::string stem = slot == 0 ? "swapchain" : std::format("swapchain{}", slot);
   if (*view == Trace::Readback::ViewKind::Swapchain && slot != 0 && !Game::Registry::HasSupportedApi({Api::Vulkan}))
      return Error("'slot' of the swapchain is its place in a Vulkan present with several: this game's have one");
   if (registered)
   {
      target.registered = view_name.substr(REGISTERED.size());
      stem = target.registered;
      std::ranges::replace_if(stem, [](char character) { return !std::isalnum(static_cast<unsigned char>(character)) && character != '.' && character != '-'; }, '_');
   }
   if (!target.IsPresent())
   {
      const std::expected<CallTarget, std::string> call = ResolveCall(request);
      if (!call)
         return Error(call.error());
      target.hash = call->hash;
      target.stage = call->stage;
      target.instance = call->instance;
      target.luma_pass = call->luma_pass;
      if (call->luma_pass.empty())
         reply.hash = FormatHash(call->hash);
      else
         reply.luma_pass = call->luma_pass;
      reply.stage = std::string(GetStageName(call->stage));
      reply.instance = call->instance;
      stem = std::format("{}_{}{}", GetStem(*call), view_name, slot);
      if (space != 0)
      {
         stem += std::format("_space{}", space);
         reply.space = space;
      }
   }
   std::expected<std::vector<Trace::Readback::Result>, std::string> results = Trace::Readback::Read(std::move(target), GetDeadline(request), &IsClientGone);
   if (!results)
      return Error(std::move(results.error()));
   Trace::Readback::Result& result = results->front();
   if (!result.texture)
      return Error(result.error.empty() ? std::string("the readback failed") : std::move(result.error));
   std::expected<std::string, std::string> path = WriteTexture(directory, stem, *result.texture);
   if (!path)
      return Error(std::move(path.error()));
   reply.view = view_name;
   reply.slot = slot;
   WriteTextureFields(reply, std::move(*path), *result.texture);
   if (*view == Trace::Readback::ViewKind::Swapchain)
      reply.note = "Read at present, before Luma's overlay";
   else if (registered)
      reply.note = "Read at present: what the last frames wrote to it";
   return Utils::Json::Write(reply);
}

// Several views and constant buffers of one call, all from the same frame
std::string ReadPass(const Request& request)
{
   Replies::ReadPass reply;
   reply.ignored_args = GetIgnoredArgs(request, {"index", "hash", "instance", "reads", "original", "replaced", "max_mb"});
   std::expected<std::vector<NamedView>, std::string> reads = ParsePassReads(request);
   if (!reads)
      return Error(std::move(reads.error()));
   const std::expected<CallTarget, std::string> call = ResolveCall(request);
   if (!call)
      return Error(call.error());
   Trace::Readback::Target target = {.hash = call->hash, .stage = call->stage, .instance = call->instance, .luma_pass = call->luma_pass, .original = GetBool(request, "original")};
   for (const NamedView& read : *reads)
      target.views.push_back(read.view);
   if (reads->size() > 1)
      target.max_bytes = uint64_t(GetNumber(request, "max_mb", MAX_PASS_READ_MB, 1, MAX_PASS_READ_MB)) << 20;
   std::expected<std::vector<Trace::Readback::Result>, std::string> results = Trace::Readback::Read(std::move(target), GetDeadline(request), &IsClientGone);
   if (!results)
      return Error(std::move(results.error()));
   if (call->luma_pass.empty())
      reply.hash = FormatHash(call->hash);
   else
      reply.luma_pass = call->luma_pass;
   reply.stage = std::string(GetStageName(call->stage));
   reply.instance = call->instance;
   reply.frame = Shaders::GetFrame();
   for (size_t i = 0; i < reads->size() && i < results->size(); i++)
   {
      const NamedView& read = (*reads)[i];
      Trace::Readback::Result& result = (*results)[i];
      Replies::PassRead& entry = reply.reads.emplace_back();
      entry.read = read.name;
      if (result.texture)
      {
         std::expected<std::string, std::string> path =
            WriteTexture(GetReadbackRoot(), std::format("{}_{}{}{}", GetStem(*call), Trace::Readback::GetName(read.view.kind), read.view.slot, read.view.space ? std::format("_space{}", read.view.space) : std::string()), *result.texture);
         if (path)
            WriteTextureFields(entry, std::move(*path), *result.texture);
         else
            entry.error = std::move(path.error());
         // Written: a pass's reads can add up to gigabytes
         result.texture.reset();
      }
      else if (result.constant_buffer)
      {
         entry.resource = std::move(result.constant_buffer->resource);
         entry.bytes = result.constant_buffer->contents.size();
         if (result.constant_buffer->constant_count)
         {
            entry.first_constant = result.constant_buffer->first_constant;
            entry.num_constants = result.constant_buffer->constant_count;
            entry.bound_range_only = true;
         }
         entry.hex_dwords = HexDwords(result.constant_buffer->contents);
      }
      else
         entry.error = result.error.empty() ? std::string("the readback failed") : std::move(result.error);
   }
   return Utils::Json::Write(reply);
}

// Restore the overlay's tracking target after the requested frames.
std::string ReadCbuffer(const Request& request)
{
   Replies::ReadCbuffer reply;
   reply.ignored_args = GetIgnoredArgs(request, {"index", "hash", "instance", "slot", "space", "frames"});
   const std::expected<CallTarget, std::string> call = ResolveCall(request);
   if (!call)
      return Error(call.error());
   if (!request.args.contains("slot"))
      return Error("pass 'slot', the constant buffer's register (Vulkan: its binding)");
   const uint32_t slot = GetNumber(request, "slot", 0, 0, UINT16_MAX);
   const uint32_t space = GetNumber(request, "space", 0, 0, UINT32_MAX);
   const uint32_t frames = GetNumber(request, "frames", 1, 1, 600);
   reply.stage = std::string(GetStageName(call->stage));
   reply.instance = call->instance;
   reply.slot = slot;
   if (space != 0)
      reply.space = space;
   // A Luma pass's cbuffers aren't tracked live: the capture holds what its Luma cbuffers (LumaData's custom values) held at its draw
   if (!call->luma_pass.empty())
   {
      reply.luma_pass = call->luma_pass;
      if (frames > 1)
         return Error("a Luma pass's cbuffers are read from the capture, one frame: capture again for another");
      const auto& buffers = call->frame->events[call->index].constant_buffers;
      const auto buffer = std::ranges::find_if(buffers, [&](const Trace::Capture::ConstantBuffer& value) {
         return value.slot == slot && value.space == space && !value.contents.empty();
      });
      if (buffer == buffers.end())
         return Error(std::format("the Luma pass {} has no captured cbuffer at b{} space{} (its Luma cbuffers are captured, see luma_trace_get)",
            call->luma_pass, slot, space));
      reply.stage = std::string(GetStageName(buffer->stage));
      reply.resource = buffer->luma_name.empty() ? buffer->id : buffer->luma_name;
      reply.bytes = buffer->contents.size();
      reply.hex_dwords = HexDwords(buffer->contents);
      reply.note = "From the capture, as bound for the pass's draw";
      return Utils::Json::Write(reply);
   }
   reply.hash = FormatHash(call->hash);
   Trace::Track::Target target = {.hash = call->hash, .stage = call->stage, .slot = slot, .instance = call->instance, .space = space};
   if (call->frame)
   {
      const auto& buffers = call->frame->events[call->index].constant_buffers;
      const auto buffer = std::ranges::find_if(buffers, [&](const Trace::Capture::ConstantBuffer& value) {
         return value.stage == call->stage && value.slot == slot && value.space == space;
      });
      if (buffer != buffers.end())
         target.luma_name = buffer->luma_name;
   }
   const std::optional<Trace::Track::Target> previous = Trace::Track::GetTarget();
   Trace::Track::SetTarget(std::move(target));
   // Frames without the call are misses: a few in a row and it's reported missing. More than a Vulkan copy takes to be done.
   constexpr uint64_t MAX_MISSED_FRAMES = 8;
   const auto deadline = GetDeadline(request);
   std::vector<Trace::Track::Reading> readings;
   uint64_t last_reading = 0;
   uint64_t waited_from = Trace::Track::GetFrame();
   std::string error;
   while (readings.size() < frames)
   {
      if (std::chrono::steady_clock::now() > deadline || IsClientGone())
      {
         error = std::format("timed out with {} of {} frames read: the game isn't presenting (minimized, paused or loading)", readings.size(), frames);
         break;
      }
      const std::optional<Trace::Track::Reading> reading = Trace::Track::GetReading();
      if (reading && !reading->stale && reading->frame > last_reading)
      {
         last_reading = reading->frame;
         waited_from = Trace::Track::GetFrame();
         readings.push_back(*reading);
         continue;
      }
      if (Trace::Track::GetFrame() > waited_from + MAX_MISSED_FRAMES)
      {
         error = std::format("the call wasn't reached, or had no constant buffer at b{} space{}, in {} frames (check 'instance', 'slot' and 'space')",
            slot, space, MAX_MISSED_FRAMES);
         break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
   }
   Trace::Track::SetTarget(previous);
   if (readings.size() < frames)
      return Error(std::move(error));
   const Trace::Track::Reading& first = readings.front();
   reply.resource = first.buffer;
   if (frames > 1)
   {
      reply.series.emplace();
      for (const Trace::Track::Reading& reading : readings)
         reply.series->push_back(std::format("{}:{}", reading.frame, HexDwords(reading.contents)));
      return Utils::Json::Write(reply);
   }
   reply.bytes = first.contents.size();
   if (first.constant_count)
   {
      reply.first_constant = first.first_constant;
      reply.num_constants = first.constant_count;
      reply.bound_range_only = true;
   }
   reply.hex_dwords = HexDwords(first.contents);
   return Utils::Json::Write(reply);
}
} // namespace Tools
} // namespace Mcp
} // namespace Luma
#endif
