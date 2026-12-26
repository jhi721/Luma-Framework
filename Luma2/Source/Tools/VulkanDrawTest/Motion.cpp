#include "Motion.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "Luma.hpp"
#include "Draw/Vulkan/VulkanDraw.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectors.hpp"
#include "Resources/Vulkan/VulkanCBufferReadback.hpp"
#include "Shaders/ShaderOutputClampSpirv.hpp"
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
uint32_t fills = 0;

void Fill(VkCommandBuffer command_buffer, DeviceData&, const Motion::Vulkan::Scene& scene)
{
   using namespace Resources::Database::Vulkan;
   const Image depth = FindBoundDepth(command_buffer);
   fills += scene.has_marker && Draw::Vulkan::DispatchCompute(command_buffer, {.name = "MotionTest fill", .shader = "MotionTest_Fill"_h, .inputs = {.sources = {&depth, 1}}, .outputs = {scene.texture}, .groups = {(scene.size.x + 7) / 8, (scene.size.y + 7) / 8, 1}});
}

// A game's is constexpr: this one changes only between the app's frames
Motion::Vulkan::Config config = {
   .accept_scene = [](const Motion::Vulkan::PassTargets& targets) {
      const bool is_scene = targets.depth.image == options.scene || (options.masks_only && !targets.colors.empty() && targets.colors[0].image == options.scene);
      return is_scene ? Motion::Vulkan::ScenePass(options.pass) : Motion::Vulkan::ScenePass::None; },
   .get_jitter = [](const DeviceData&, Math::uint2) { return Math::float2(options.jitter[0], options.jitter[1]); },
   .reactive_mask_used = [](const DeviceData&) { return options.masks; },
   .can_fill = [](const DeviceData&) { return options.can_fill; },
};

// What a module finds for each draw: here the app has all draws' constants in one place
Motion::Vulkan::DrawConstants FindConstants(const Motion::Vulkan::DrawInfo& draw)
{
   namespace Readback = Resources::CBufferReadback::Vulkan;
   Motion::Vulkan::DrawConstants found;
   if (options.constants == 4)
   {
      float object[28]; // Motion.hlsl's Object
      if (!Readback::ReadNow(draw.command_buffer, ShaderStage::Vertex, 0, 0, 0, std::as_writable_bytes(std::span(object))))
         return found;
      std::copy_n(object, 16, found.camera.emplace().begin());
      std::copy_n(object + 16, 12, found.transform.emplace().begin());
      return found;
   }
   std::array<float, 4> registers[10];
   if (!Readback::ReadPushedNow(draw.command_buffer, 16, 0, std::as_writable_bytes(std::span(registers))))
      return found;
   std::memcpy(found.camera.emplace().data(), registers, sizeof(*found.camera));
   found.pre_view_translation = {registers[5][0], registers[5][1], registers[5][2]};
   Motion::ObjectTransform& transform = found.transform.emplace();
   for (size_t row = 0; row < 3; row++)
   {
      for (size_t column = 0; column < 4; column++)
         transform[row * 4 + column] = registers[6 + column][row];
   }
   return found;
}

bool FindTransform(const Motion::Vulkan::DrawInfo& draw, Motion::ObjectTransform* transform)
{
   if (options.constants != 5 || draw.push_constants.size() < TRANSFORM_OFFSET + sizeof(*transform))
      return false;
   std::memcpy(transform->data(), draw.push_constants.data() + TRANSFORM_OFFSET, sizeof(*transform));
   return true;
}

// The first one is a game's own, the second one can't be made
std::vector<uint32_t> PatchPixelShader(Motion::PixelPatch patch, std::span<const uint32_t> code, std::string* error)
{
   if (patch == Motion::PixelPatch::Game0)
      return Shaders::Patching::WriteSpirvReactiveMask(code, Shaders::Patching::ReactiveMask::AdditiveOne).value_or(std::vector<uint32_t>());
   *error = "the test refuses its patch";
   return {};
}

bool IsSameCamera(const std::array<float, 16>& camera, const std::array<float, 16>& frame_camera)
{
   return std::abs(camera[3] - frame_camera[3]) < 4 * 2.f / 64.f;
}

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
   static constexpr Motion::Vulkan::Config UNUSED_MASKS = {.accept_scene = [](const Motion::Vulkan::PassTargets&) { return Motion::Vulkan::ScenePass::MotionVectors; }, .masks_only = true};
   refuses_bad = !Motion::Vulkan::AddEvents(NOTHING) && !Motion::Vulkan::AddEvents(UNUSED_MASKS);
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
   const auto kind = ConstantsSource::Kind(options.constants == 1 ? uint32_t(ConstantsSource::Kind::Buffer) : options.constants == 2 || options.constants >= 5 ? uint32_t(ConstantsSource::Kind::PushConstants)
                                                                                                                                                               : 0u);
   config.frame_camera = {.kind = kind};
   config.tie_break = {.kind = options.constants == 5 ? ConstantsSource::Kind::None : kind, .offset = TRANSFORM_OFFSET};
   config.find_transform = options.constants >= 5 ? &FindTransform : nullptr;
   config.find_constants = options.constants == 3 || options.constants == 4 ? &FindConstants : nullptr;
   config.camera_row_vectors = options.constants == 3;
   config.is_excluded_pixel_shader = options.excludes_blended ? [](uint32_t) { return true; } : nullptr;
   config.fill_markers_before_blend = options.fills_before_blend ? &Fill : nullptr;
   config.mask_unmatched_blended = options.masks_unmatched ? [](const DeviceData&) { return true; } : nullptr;
   config.previous_vertices = options.previous_vertices;
   config.streamed_vertices = options.streamed_vertices;
   config.frame_camera_only = options.frame_camera_only;
   config.masks_only = options.masks_only;
   config.additive_one_mask = options.masks_added;
   config.unmasked_depth_writes = options.unmasked_depth_writes;
   config.get_mask_patch = options.mask_patch >= 0 ? [](const VkPipelineColorBlendAttachmentState& blend, uint32_t, bool writes_depth) { return blend.blendEnable && !writes_depth ? Motion::PixelPatch(options.mask_patch) : Motion::PixelPatch::Count; } : nullptr;
   config.patch_pixel_shader = &PatchPixelShader;
   config.targets_only = options.targets_only;
   config.mask_targets_only = options.mask_targets_only;
   config.patches_replacement = options.patches_files ? [](uint32_t) { return true; } : nullptr;
   config.drawn_with_frame_camera = options.rounded_cameras ? &IsSameCamera : nullptr;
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
      .has_marker = found->has_marker,
      .has_device_depth = found->device_depth && found->device_depth.format == VK_FORMAT_R32_SFLOAT && found->device_depth.extent.width == found->size.x && found->device_depth.extent.height == found->size.y,
      .masks = found->mask_draws.image,
      .has_targets = found->reactive && found->transparency};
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

// Since the last call
extern "C" __declspec(dllexport) uint32_t LumaMotionFills()
{
   return std::exchange(fills, 0);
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
      .previous_vertices = last.previous_vertices,
      .reactive = last.reactive_draws};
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
