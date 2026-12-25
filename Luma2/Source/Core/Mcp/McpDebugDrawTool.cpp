#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "Display/Swapchain.hpp"
#include "Display/Vulkan/VulkanMirror.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Trace/DebugDraw.hpp"
#include "Trace/FrameCapture.hpp"
#include "Utils/Format.hpp"
#include "Utils/Json.hpp"

namespace Luma {
namespace Mcp {
// In a named namespace: glaze can't reflect types with internal linkage
namespace Replies {
struct DebugDraw
{
   bool ok = true;
   bool active = false;
   bool shown = false; // A copy of the target is on screen
   std::string target;
   std::optional<std::string> format;
   std::optional<std::array<uint32_t, 4>> size; // Width, height, depth or layers, mips
   std::optional<std::string> problem;
   std::optional<std::string> option_problem; // Why freeze_inputs or disable_blends isn't applied
   std::map<std::string, int32_t> options;
   std::vector<std::string> ignored_args;
};
} // namespace Replies

namespace {
using Trace::DebugDraw::Options;
using Trace::DebugDraw::PassTarget;
using Trace::DebugDraw::ViewMode;

// Presents to wait for the target's first copy: a command buffer can be recorded a few frames before it's submitted
constexpr uint32_t FRAMES = 12;

constexpr std::array<std::pair<std::string_view, bool Options::*>, 25> OPTIONS = {{
   {"fullscreen", &Options::fullscreen},
   {"render_resolution_scale", &Options::render_resolution_scale},
   {"show_alpha", &Options::show_alpha},
   {"premultiply_alpha", &Options::premultiply_alpha},
   {"invert_colors", &Options::invert_colors},
   {"linear_to_gamma", &Options::linear_to_gamma},
   {"gamma_to_linear", &Options::gamma_to_linear},
   {"flip_y", &Options::flip_y},
   {"abs", &Options::do_abs},
   {"saturate", &Options::do_saturate},
   {"red_only", &Options::red_only},
   {"background_passthrough", &Options::background_passthrough},
   {"zoom_4x", &Options::zoom_4x},
   {"bilinear", &Options::bilinear},
   {"tonemap", &Options::tonemap},
   {"srgb", &Options::srgb},
   {"uv_to_pixel_space", &Options::uv_to_pixel_space},
   {"denormalize", &Options::denormalize},
   {"auto_gamma", &Options::auto_gamma},
   {"auto_clear_texture", &Options::auto_clear_texture},
   {"filter_by_thread", &Options::filter_by_thread},
   {"match_native_object", &Options::match_native_object},
   {"freeze_inputs", &Options::freeze_inputs},
   {"disable_blends", &Options::disable_blends},
   {"replaced_pass", &Options::replaced_pass},
}};

std::optional<ViewMode> ParseMode(std::string_view name)
{
   constexpr std::array<std::pair<std::string_view, ViewMode>, 5> MODES = {{{"rtv", ViewMode::RenderTarget}, {"srv", ViewMode::ShaderResource},
      {"uav", ViewMode::UnorderedAccess}, {"depth", ViewMode::Depth}, {"stencil", ViewMode::Stencil}}};
   const auto it = std::ranges::find(MODES, name, &std::pair<std::string_view, ViewMode>::first);
   return it != MODES.end() ? std::optional(it->second) : std::nullopt;
}

// "tonemap=0,show_alpha=1" on top of `options`, or why it isn't
std::string ParseOptions(std::string_view text, Options& options)
{
   for (const auto part : std::views::split(text, ','))
   {
      const std::string_view entry(part.begin(), part.end());
      const size_t equals = entry.find('=');
      const std::string_view value = equals != std::string_view::npos ? entry.substr(equals + 1) : "";
      const auto option = std::ranges::find(OPTIONS, entry.substr(0, equals), &std::pair<std::string_view, bool Options::*>::first);
      if (option == OPTIONS.end() || (value != "0" && value != "1"))
         return std::format("'{}' isn't an option: pass <name>=0 or 1, the names are in the reply without arguments", entry);
      options.*option->second = value == "1";
   }
   return {};
}

// The call at `index` of the last capture or of the `hash` shader, or why there is none
std::expected<PassTarget, std::string> MakeTarget(const Request& request)
{
   PassTarget target;
   if (request.args.contains("index"))
   {
      const std::shared_ptr<const Trace::Capture::Frame> frame = Trace::Capture::GetLast();
      const uint32_t index = GetNumber(request, "index", UINT32_MAX, 0, UINT32_MAX);
      if (!frame || index >= frame->events.size())
         return std::unexpected(std::format("trace index {} is out of range (captured {}), run luma_trace_capture first", index, frame ? frame->events.size() : 0));
      const Trace::Capture::Event& event = frame->events[index];
      const Trace::Capture::Shader* shader = Trace::Capture::GetPrimaryShader(event);
      if (event.type == Trace::Capture::EventType::LumaPass)
         return PassTarget{.luma_pass = event.name, .instance = int32_t(Trace::Capture::GetNamedPassInstance(*frame, index, event.name))};
      if (!shader || !shader->hash)
         return std::unexpected(std::format("trace index {} isn't a call of a shader", index));
      if (!Shaders::Database::Find(shader->hash))
         return std::unexpected(std::format("trace index {} runs shaders Luma only lists (ray tracing), its views can't be read", index));
      target.shader_hash = shader->hash;
      target.stage = shader->stage;
      target.instance = int32_t(Trace::Capture::GetInstance(*frame, index, shader->stage, shader->hash));
      return target;
   }
   const std::optional<uint32_t> hash = GetHash(request);
   const Shaders::Database::Shader* shader = hash ? Shaders::Database::Find(*hash) : nullptr;
   if (!shader)
      return std::unexpected("pass 'index' (from luma_trace_list), the 'hash' of a shader the game created, or a 'resource' address");
   target.shader_hash = *hash;
   target.stage = shader->stage;
   // Its last call without one
   if (request.args.contains("instance"))
      target.instance = int32_t(GetNumber(request, "instance", 0, 0, INT32_MAX));
   return target;
}

Replies::DebugDraw Describe()
{
   Replies::DebugDraw reply = {.active = Trace::DebugDraw::IsActive(), .target = Trace::DebugDraw::DescribeTarget()};
   const Trace::DebugDraw::SnapshotInfo info = Trace::DebugDraw::GetSnapshotInfo();
   const Options options = Trace::DebugDraw::GetOptions();
   for (const auto& [name, member] : OPTIONS)
      reply.options.emplace(name, options.*member);
   reply.options.emplace("mip", options.mip_level);
   if (!reply.active)
      return reply;
   const std::shared_ptr<Shaders::Store> store = Shaders::GetShownStore();
   const bool composes = Display::Swapchain::ManagesOutput(Display::Swapchain::GetMode()) && (!store || store->api != Api::Vulkan || Display::Swapchain::Vulkan::HasMirrors());
   reply.shown = info.valid && composes;
   if (info.valid)
   {
      reply.format = std::string(Utils::Format::GetName(uint32_t(info.format)));
      reply.size = info.size;
   }
   if (std::string problem = Trace::DebugDraw::GetOptionProblem(); !problem.empty())
      reply.option_problem = std::move(problem);
   if (std::string problem = Trace::DebugDraw::GetProblem(); !problem.empty())
      reply.problem = std::move(problem);
   else if (!info.valid)
      reply.problem = "the target wasn't drawn, or not in a way Luma can copy it";
   else if (!composes)
      reply.problem = "the game presents by itself (see the swapchain mode, and the log): the copy isn't on screen";
   return reply;
}
} // namespace

namespace Tools {
std::string DebugDraw(const Request& request)
{
   std::vector<std::string> ignored = GetIgnoredArgs(request, {"index", "hash", "instance", "resource", "view", "slot", "space", "mip", "options", "off"});
   const auto options_text = request.args.find("options");
   // Before the target changes: what's refused changes nothing
   if (options_text != request.args.end())
   {
      Options options;
      if (std::string error = ParseOptions(options_text->second, options); !error.empty())
         return Error(std::move(error));
      if ((options.freeze_inputs || options.disable_blends || options.replaced_pass) && !Trace::DebugDraw::HasCallOptions(Shaders::GetShownStore().get()))
         return Error("freeze_inputs, disable_blends and replaced_pass are only for D3D11 and Vulkan");
   }
   if (GetBool(request, "off"))
      Trace::DebugDraw::Clear();
   else if (const auto resource = request.args.find("resource"); resource != request.args.end())
   {
      if (!Trace::DebugDraw::IsAddress(resource->second))
         return Error(std::format("'{}' isn't a resource's address, like the 'resource' of luma_trace_get's views", resource->second));
      Trace::DebugDraw::SetTarget(resource->second);
   }
   else if (request.args.contains("index") || request.args.contains("hash"))
   {
      std::expected<PassTarget, std::string> target = MakeTarget(request);
      if (!target)
         return Error(std::move(target.error()));
      const auto name = request.args.find("view");
      const std::optional<ViewMode> mode = name != request.args.end() ? ParseMode(name->second)
         : target->stage == ShaderStage::Compute                      ? std::optional(ViewMode::UnorderedAccess)
                                                                      : std::optional(ViewMode::RenderTarget);
      if (!mode)
         return Error("'view' must be rtv, srv, uav, depth or stencil");
      target->mode = *mode;
      target->slot = GetNumber(request, "slot", 0, 0, UINT16_MAX);
      target->space = GetNumber(request, "space", 0, 0, UINT32_MAX);
      target->mip = GetNumber(request, "mip", 0, 0, 14);
      Trace::DebugDraw::SetPassTarget(std::move(*target));
   }
   if (options_text != request.args.end())
   {
      // On top of those the target set
      Options options = Trace::DebugDraw::GetOptions();
      ParseOptions(options_text->second, options);
      Trace::DebugDraw::SetOptions(options);
   }
   if (request.args.contains("mip"))
   {
      Options options = Trace::DebugDraw::GetOptions();
      options.mip_level = int32_t(GetNumber(request, "mip", 0, 0, 14));
      Trace::DebugDraw::SetOptions(options);
   }
   return RunAtPresents(
      [ignored, presents = 0u]() mutable -> std::optional<std::string> {
         // The jobs run before the present's composition: one more for the first copy to be on screen
         const bool valid = Trace::DebugDraw::GetSnapshotInfo().valid;
         if (Trace::DebugDraw::IsActive() && ++presents < FRAMES && (!valid || presents < 2))
            return std::nullopt;
         Replies::DebugDraw reply = Describe();
         reply.ignored_args = std::move(ignored);
         return Utils::Json::Write(reply);
      },
      GetTimeout(request));
}
} // namespace Tools
} // namespace Mcp
} // namespace Luma
#endif
