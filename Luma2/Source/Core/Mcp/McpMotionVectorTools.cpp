#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "Effects/MotionVectors/D3D11/D3D11MotionVectors.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectors.hpp"
#include "Hooks/Vulkan/VulkanTable.hpp"
#include "Trace/FrameCapture.hpp"
#include "Utils/Format.hpp"
#include "Utils/Json.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Mcp {
namespace MV = Effects::MotionVectors;

// In a named namespace: glaze can't reflect types with internal linkage
namespace Replies {
struct MvShader
{
   std::string hash;
   std::string stage;
   std::string patch;
   bool patched = false;
   std::optional<std::string> variant;
   std::optional<std::string> refusal;
   std::optional<uint32_t> camera_offset;
};

struct MvTexture
{
   std::string name;
   std::string resource; // As the trace names it
   uint32_t width = 0;
   uint32_t height = 0;
   std::string format;
};

struct MvDevice
{
   std::string api;
   bool masks_only = false;
   bool active = false;
   uint32_t frame = 0;
   std::map<std::string, uint32_t> last_stats; // The last complete frame's
   std::vector<MvTexture> textures;
   // Vulkan's: the passes and pipelines without motion vectors by the reason, and what was copied for the next frame
   std::map<std::string, uint32_t> refusals;
   std::optional<uint64_t> history_bytes;
};

struct MvTotals
{
   uint32_t vs_patched = 0;
   uint32_t vs_refused = 0;
   uint32_t ps_patched = 0;
   uint32_t ps_refused = 0;
};

struct MvPatches
{
   bool ok = true;
   std::vector<MvShader> shaders;
   MvTotals totals;
   size_t matched = 0;
   size_t offset = 0;
   size_t returned = 0;
   std::vector<MvDevice> devices;
   std::vector<std::string> ignored_args;
};
} // namespace Replies

namespace {
std::map<std::string, uint32_t> GetStats(const MV::Stats& stats)
{
   const std::pair<const char*, uint32_t> counts[] = {
      {"draws", stats.motion_vector_draws},
      {"jitter_draws", stats.jitter_draws},
      {"reactive_draws", stats.reactive_draws},
      {"matched", stats.matched},
      {"previous_palettes", stats.previous_palettes},
      {"camera_only", stats.camera_only},
      {"other_camera", stats.other_camera},
      {"uncopied", stats.uncopied},
      {"maps", stats.maps},
      {"updates", stats.updates},
      {"other_maps", stats.other_maps},
      {"untransformed", stats.untransformed},
      {"unmatched_new_key", stats.unmatched_new_key},
      {"unmatched_candidates", stats.unmatched_candidates},
      {"inexact_matches", stats.inexact_matches},
      {"tiebreak_collisions", stats.tiebreak_collisions},
      {"view_restarts", stats.view_restarts},
      {"cpu_vertex_draws", stats.cpu_vertex_draws},
      {"cpu_vertex_matched", stats.cpu_vertex_matched},
      {"previous_vertices", stats.previous_vertices},
      {"vertex_writes", stats.vertex_writes},
      {"vertex_copies", stats.vertex_copies},
      {"vertex_copies_clipped", stats.vertex_copies_clipped},
      {"no_input_position", stats.no_input_position},
      {"vertex_stream_bytes", stats.vertex_stream_bytes},
      {"vertex_stream_full", stats.vertex_stream_full},
      {"vertex_runs_lost", stats.vertex_runs_lost},
      {"vertex_source_discards", stats.vertex_source_discards},
      {"run_place_misses", stats.run_place_misses},
   };
   // In MV::Reject's order
   constexpr const char* REJECTS[] = {"extra_target", "no_scene", "depth_test", "blend", "other_depth_color", "format", "size", "create", "shaders", "no_camera", "other_camera"};
   static_assert(std::size(REJECTS) == size_t(MV::Reject::Count));
   static_assert(sizeof(MV::Stats) == (std::size(counts) + std::size(REJECTS)) * sizeof(uint32_t), "a count isn't listed");
   std::map<std::string, uint32_t> named(std::begin(counts), std::end(counts));
   for (size_t i = 0; i < std::size(REJECTS); i++)
      named.emplace(std::format("rejected.{}", REJECTS[i]), stats.rejected[i]);
   return named;
}
} // namespace

namespace Tools {
// On the pipe thread: it answers while the game isn't presenting too
std::string MvPatches(const Request& request)
{
   std::vector<MV::D3D11::Snapshot> snapshots = MV::D3D11::GetSnapshots();
   std::vector<MV::Vulkan::Snapshot> vulkan_snapshots = MV::Vulkan::GetSnapshots();
   if (snapshots.empty() && vulkan_snapshots.empty())
      return Error("this game doesn't use Core's motion vector module (Effects/MotionVectors, D3D11 or Vulkan), or has no device yet");
   const bool refused_only = GetBool(request, "refused_only");
   const auto stage = request.args.find("stage");
   const uint32_t limit = GetNumber(request, "limit", 200, 1, 100000);
   Replies::MvPatches reply;
   reply.offset = GetNumber(request, "offset", 0, 0, UINT32_MAX);
   reply.ignored_args = GetIgnoredArgs(request, {"refused_only", "stage", "offset", "limit"});
   // The place in the reply of a shader counted already, null when it isn't asked for
   const auto add = [&](uint32_t hash, ShaderStage shader_stage, std::string& patch, bool patched, std::string& refusal) -> Replies::MvShader* {
      const std::string_view stage_name = GetStageName(shader_stage);
      if ((refused_only && patched) || (stage != request.args.end() && _stricmp(stage->second.c_str(), stage_name.data()) != 0))
         return nullptr;
      const size_t index = reply.matched++;
      if (index < reply.offset || index - reply.offset >= limit)
         return nullptr;
      Replies::MvShader& shader = reply.shaders.emplace_back(Replies::MvShader{.hash = FormatHash(hash), .stage = std::string(stage_name), .patch = std::move(patch), .patched = patched});
      if (!patched)
         shader.refusal = std::move(refusal);
      return &shader;
   };
   for (MV::D3D11::Snapshot& snapshot : snapshots)
   {
      Replies::MvDevice& device = reply.devices.emplace_back(Replies::MvDevice{.api = "D3D11", .masks_only = snapshot.masks_only, .active = snapshot.active, .frame = snapshot.frame, .last_stats = GetStats(snapshot.last_stats)});
      for (const MV::D3D11::TextureRecord& texture : snapshot.textures)
         device.textures.push_back({texture.name, Trace::Capture::GetObjectId(texture.resource), texture.size.x, texture.size.y, std::string(Utils::Format::GetName(texture.format))});
      // The maps' order changes as they grow: sorted, so paging holds
      std::ranges::sort(snapshot.shaders, {}, [](const MV::D3D11::PatchRecord& record) { return std::tie(record.stage, record.hash, record.patch, record.variant); });
      for (MV::D3D11::PatchRecord& record : snapshot.shaders)
      {
         const bool vertex = record.stage == ShaderStage::Vertex;
         if (vertex)
            (record.patched ? reply.totals.vs_patched : reply.totals.vs_refused)++;
         else
            (record.patched ? reply.totals.ps_patched : reply.totals.ps_refused)++;
         Replies::MvShader* const shader = add(record.hash, record.stage, record.patch, record.patched, record.refusal);
         if (!shader)
            continue;
         if (!record.variant.empty())
            shader->variant = std::move(record.variant);
         if (record.patched && vertex)
            shader->camera_offset = record.camera_offset;
      }
   }
   for (MV::Vulkan::Snapshot& snapshot : vulkan_snapshots)
   {
      Replies::MvDevice& device = reply.devices.emplace_back(Replies::MvDevice{
         .api = "Vulkan", .masks_only = snapshot.masks_only, .active = snapshot.active, .frame = snapshot.frame, .last_stats = GetStats(snapshot.last_stats), .history_bytes = snapshot.history_bytes});
      for (const auto& [name, texture] : snapshot.textures)
         device.textures.push_back({name, Trace::Capture::GetObjectId(reinterpret_cast<const void*>(uintptr_t(Hooks::Vulkan::ToId(texture.image)))),
            texture.extent.width, texture.extent.height, std::string(Utils::Format::GetName(Utils::Format::Vulkan::ToDXGI(texture.format)))});
      for (const MV::Vulkan::RefusalRecord& refusal : snapshot.refusals)
         device.refusals.emplace(refusal.reason, refusal.count);
      for (MV::Vulkan::PatchRecord& record : snapshot.shaders)
      {
         if (record.stage == ShaderStage::Vertex)
            (record.patched ? reply.totals.vs_patched : reply.totals.vs_refused)++;
         else
            (record.patched ? reply.totals.ps_patched : reply.totals.ps_refused)++;
         add(record.hash, record.stage, record.patch, record.patched, record.refusal);
      }
   }
   reply.returned = reply.shaders.size();
   return Utils::Json::Write(reply);
}
} // namespace Tools
} // namespace Mcp
} // namespace Luma
#endif
