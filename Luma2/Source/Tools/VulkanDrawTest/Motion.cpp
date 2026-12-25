#include "Motion.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <variant>

#include "Luma.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectors.hpp"
#include "Shaders/ShadersModule.hpp"

using namespace Luma;
namespace Motion = Effects::MotionVectors;
using Motion::Vulkan::ConstantsSource;

// ---- The module of MotionTest.cpp's app ----

namespace {
constexpr uint32_t TRANSFORM_OFFSET = 64; // After the camera, in Motion.hlsl's constants
MotionOptions options;
VkDevice device = VK_NULL_HANDLE;
bool refuses_bad = false, refuses_second = false;

// A game's is constexpr: this one changes only between the app's frames
Motion::Vulkan::Config config = {
   .accept_scene = [](const Motion::Vulkan::PassTargets& targets) { return targets.depth.image == options.scene ? Motion::Vulkan::ScenePass(options.pass) : Motion::Vulkan::ScenePass::None; },
   .get_jitter = [](const DeviceData&, Math::uint2) { return Math::float2(options.jitter[0], options.jitter[1]); },
   .can_fill = [](const DeviceData&) { return options.can_fill; },
};

Motion::Vulkan::State& GetState()
{
   return *Motion::Vulkan::GetState(device);
}
} // namespace

void InitMotion()
{
   Game::SetEvents(Game::Events{.on_init_device = [](DeviceData& data) { device = std::get<VkDevice>(data.device); }});
   // TestScaled's targets, in the size of the others
   Resources::Upgrade::SetRules({.custom_dimensions = {{.filter = {40, 40}, .size = {64, 64}}}});
   static constexpr Motion::Vulkan::Config NOTHING = {};
   refuses_bad = !Motion::Vulkan::AddEvents(NOTHING);
   Motion::Vulkan::AddEvents(config);
   refuses_second = !Motion::Vulkan::AddEvents(config);
}

extern "C" __declspec(dllexport) bool LumaMotionRefusesConfigs()
{
   return refuses_bad && refuses_second;
}

extern "C" __declspec(dllexport) void LumaMotionSet(const MotionOptions* wanted)
{
   options = *wanted;
   const auto kind = ConstantsSource::Kind(options.constants == 1 ? uint32_t(ConstantsSource::Kind::Buffer) : options.constants == 2 ? uint32_t(ConstantsSource::Kind::PushConstants)
                                                                                                                                     : 0u);
   config.frame_camera = {.kind = kind};
   config.tie_break = {.kind = kind, .offset = TRANSFORM_OFFSET};
   config.previous_vertices = options.previous_vertices;
   config.streamed_vertices = options.streamed_vertices;
   config.frame_camera_only = options.frame_camera_only;
}

extern "C" __declspec(dllexport) bool LumaMotionEndFrame(bool active)
{
   Shaders::CountFrame(device); // Most of the app's aren't presented
   Motion::Vulkan::EndFrame(GetState(), active);
   return Motion::Vulkan::IsActive(GetState());
}

extern "C" __declspec(dllexport) bool LumaMotionEndScene(MotionScene* scene)
{
   const std::optional<Motion::Vulkan::Scene> found = Motion::Vulkan::EndScene(GetState());
   if (!found)
      return false;
   *scene = {.image = found->texture.image,
      .width = found->size.x,
      .height = found->size.y,
      .jitter = {found->jitter.x, found->jitter.y},
      .jitter_ndc = {found->jitter_ndc.x, found->jitter_ndc.y},
      .has_marker = found->has_marker};
   std::ranges::transform(found->reprojection.m, scene->reprojection, [](double value) { return float(value); });
   return true;
}

extern "C" __declspec(dllexport) void LumaMotionSetCamera(const float* view_projection)
{
   std::array<float, 16> matrix;
   std::copy_n(view_projection, matrix.size(), matrix.begin());
   Motion::Vulkan::SetFrameCamera(GetState(), matrix);
}

extern "C" __declspec(dllexport) void LumaMotionRestartView()
{
   Motion::Vulkan::RestartView(GetState());
}

extern "C" __declspec(dllexport) void LumaMotionRelease()
{
   Motion::Vulkan::ReleaseSceneResources(GetState());
}

extern "C" __declspec(dllexport) void LumaMotionStats(MotionStats* stats)
{
   const Motion::Stats last = Motion::Vulkan::GetLastStats(GetState());
   *stats = {.draws = last.motion_vector_draws,
      .jittered = last.jitter_draws,
      .matched = last.matched,
      .camera_only = last.camera_only,
      .other_camera = last.other_camera,
      .uncopied = last.uncopied,
      .untransformed = last.untransformed,
      .inexact = last.inexact_matches,
      .previous_vertices = last.previous_vertices};
   static_assert(std::size(decltype(stats->rejected){}) == std::size(decltype(last.rejected){}));
   std::ranges::copy(last.rejected, stats->rejected);
}

#if DEVELOPMENT
// How often what has `reason` in its text was refused, patched shaders included: what the dev MCP tells too
extern "C" __declspec(dllexport) uint32_t LumaMotionRefusals(const char* reason)
{
   uint32_t count = 0;
   for (const Motion::Vulkan::Snapshot& snapshot : Motion::Vulkan::GetSnapshots())
   {
      for (const Motion::Vulkan::RefusalRecord& refusal : snapshot.refusals)
         count += refusal.reason.contains(reason) ? refusal.count : 0;
   }
   return count;
}

extern "C" __declspec(dllexport) uint64_t LumaMotionHistoryBytes()
{
   const auto snapshots = Motion::Vulkan::GetSnapshots();
   return snapshots.empty() ? 0 : snapshots.front().history_bytes;
}
#endif
