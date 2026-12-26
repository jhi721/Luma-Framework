#include "Luma.hpp"
#include "DeviceData/ViewProjectionCamera.hpp"
#include "Effects/Bloom/Vulkan/VulkanBloom.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectors.hpp"
#include "Effects/RCAS/Vulkan/VulkanRcas.hpp"
#include "Effects/SMAA/Vulkan/VulkanSmaa.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Log/Log.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"
#include "Shaders/ShaderOutputClamp.hpp"
#include "Trace/DebugDraw.hpp"
#include "Trace/Trace.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "UI/UI.hpp"
#include "DrawConstants.hpp"
#include "ShaderKeys.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <format>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

using namespace Luma;

// Borderlands 2 (2012, Steam) is x86 UE3 on D3D9: it runs through DXVK, whose d3d9.dll loads Luma as the game folder's vulkan-1.dll.

struct Luma::Game::GameDeviceData
{
   std::atomic<float> bloom_threshold = -1.f; // The area's, from the game's bright pass. Negative until its first one.
   // Between the threads that record and that present
   std::atomic<bool> restart = false; // Luma was off, or the swapchain is another one: no history from before
   std::atomic<bool> jitter = false; // The upscaler drew the last frame: a frame it skips would reach the screen jittered
   std::atomic<uint32_t> presents = 0; // Since the last frame's end
   std::atomic<VkCommandBuffer> command_buffer = VK_NULL_HANDLE; // The last one the game drew in

   // The rest is the recording thread's. A frame ends where DXVK draws to the swapchain.
   VkImage graded = VK_NULL_HANDLE; // What the tonemap drew to, until the end of the frame
   VkImage scene = VK_NULL_HANDLE; // What the last tonemap read
   Math::uint2 view_size = {}; // Of the last tonemap's target: smaller than the swapchain when the game's resolution is, DXVK stretches it
   uint32_t frame = 0;
   bool frame_open = false; // The game drew something in it
   bool scene_opened = false;
   bool scene_done = false; // Its first post pass came
   Resources::Database::Vulkan::Image scene_target; // The game's fp16 one, from the first opaque draw into it on
   VkImageLayout scene_layout = VK_IMAGE_LAYOUT_UNDEFINED; // Its layout where the last command buffer that told it ended
   Resources::Database::Vulkan::Image motion_vectors; // Once the scene is done
   float exposure = 1.f; // The last tonemap's

   // Decided where the last frame ended
   bool sr_active = false;
   bool generates = false;
   bool t2x = false;
   bool sr_drawn = false;
   int t2x_phase = -1; // Chosen when the scene opens, -1 without jitter
   bool t2x_resolved = false;
   bool t2x_history = false; // The previous frame resolved
};

namespace {
namespace DB = Resources::Database;
namespace FG = Effects::FG;
namespace MV = Effects::MotionVectors;
namespace SR = Effects::SR;
using Game::DrawResult;
using Game::Vulkan::Call;
using Resources::LumaCBuffers::cb_luma_global_settings;

float luma_bloom_enable = 1.f;
int32_t hide_gameplay_ui = 0;
int32_t smaa_enable = 1;
int32_t smaa_t2x = 0;
float rcas_sharpness = 0.f;
#if DEVELOPMENT
int32_t motion_vectors_alone = 0;
int32_t force_jitter = 0;
int32_t mv_debug_view = Trace::DebugDraw::MV_VIEW_OFF;
constexpr int32_t MV_VIEW_REACTIVE = Trace::DebugDraw::MV_VIEW_FIRST_MASK;
constexpr int32_t MV_VIEW_TRANSPARENCY = MV_VIEW_REACTIVE + 1;
constexpr std::array<std::string_view, 4> MV_VIEW_LABELS = {"Off", "Motion Vectors", "Reactive Mask", "Transparency Mask"};
int32_t reactive_mask = 1;
float reactive_scale = 1.f; // Of the blended draws' reactivity (AMD's default)
float reactive_threshold = 0.5f; // Under it 0, over it 0.9 (AMD's is 0.2). 0: the scaled reactivity itself.
int32_t smaa_predication = 1;
float smaa_predication_tolerance = 0.02f;
#else
constexpr bool motion_vectors_alone = false;
constexpr bool force_jitter = false;
constexpr bool reactive_mask = true;
constexpr float reactive_scale = 1.f;
constexpr float reactive_threshold = 0.5f;
constexpr bool smaa_predication = true;
constexpr float smaa_predication_tolerance = 0.02f; // Of the view depth
#endif

constexpr double METERS = 0.01; // Of an Unreal unit
constexpr VkFormat SCENE_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;

struct Counters
{
   std::atomic<uint32_t> scenes = 0; // With motion vectors
   std::atomic<uint32_t> scenes_without_target = 0; // It, or its layout, wasn't found
   std::atomic<uint32_t> sr_draws = 0;
   std::atomic<uint32_t> smaa = 0;
   std::atomic<uint32_t> smaa_t2x = 0;
   std::atomic<uint32_t> hudless = 0;
   std::atomic<uint32_t> hidden_ui = 0;
};

Counters counters;

// Upgraded, the target no longer clamps what is drawn onto it after the tonemap
std::optional<std::vector<uint8_t>> ClampUI(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   if (stage != ShaderStage::Pixel || Shaders::GetKeyHash(hash) != ShaderKeys::UI_EMISSIVE.hash)
      return std::nullopt;
   return Shaders::Patching::ClampOutput0(code);
}

// Of the shaders the module replaces: not the movies
const std::vector<uint32_t>& GetTonemaps()
{
   static const std::vector<uint32_t> tonemaps = [] {
      std::vector<uint32_t> hashes;
      for (const ShaderKeys::Shader& shader : ShaderKeys::REPLACED)
      {
         if (shader.name.starts_with("Tonemap"))
            hashes.push_back(shader.hash);
      }
      return hashes;
   }();
   return tonemaps;
}

// ---- The scene ----

bool HasSize(const DB::Vulkan::Image& image, Math::uint2 size)
{
   const VkExtent3D extent = image.GetSize();
   return extent.width == size.x && extent.height == size.y;
}

const Tracking::Vulkan::CommandBuffer::State* FindState(VkCommandBuffer command_buffer)
{
   const auto* dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   const auto* recorded = dispatch ? Tracking::Vulkan::FindCommandBuffer(*dispatch, command_buffer) : nullptr;
   return recorded ? &recorded->state : nullptr;
}

bool IsAlphaBlended(const Tracking::Vulkan::CommandBuffer::State& state)
{
   const Tracking::Vulkan::Pipeline& pipeline = *state.pipelines[0];
   const auto& targets = std::ranges::contains(pipeline.dynamic, VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT) ? state.blend.targets : pipeline.blend.targets;
   return !targets.empty() && targets[0].blendEnable;
}

// Not a mirrored view (a planar reflection's), and one that projects: clip w is the distance along the view's direction, whose length is 1. AMD's constants
// have no numbers, so what isn't a matrix comes here too.
bool IsMainViewCamera(const std::array<float, 16>& matrix)
{
   return Math::GetDeterminant(matrix.data()) >= 0.0 && std::abs(std::hypot(matrix[3], matrix[7], matrix[11]) - 1.f) < 0.05f;
}

MV::Vulkan::ScenePass AcceptScene(const MV::Vulkan::PassTargets& targets)
{
   using MV::Vulkan::ScenePass;
   const auto* dispatch = Hooks::Vulkan::FindDeviceCached(targets.command_buffer);
   const DeviceData* data = dispatch ? Devices::Find(dispatch->device) : nullptr;
   if (!data || !data->game || data->game->scene_done)
      return ScenePass::None;
   auto& game = *data->game;
   if (targets.depth.size != game.view_size || targets.depth.samples != VK_SAMPLE_COUNT_1_BIT)
      return ScenePass::None;
   ScenePass pass = ScenePass::Jittered; // The depth prepass and the shadow masks
   if (!targets.colors.empty() && targets.colors[0].image != VK_NULL_HANDLE && targets.colors[0].format == SCENE_FORMAT)
   {
      // Another one's draws are composited after the upscaler (the separate translucency), which would leave them shaking
      if (game.scene_target && game.scene_target.image != targets.colors[0].image)
         return ScenePass::None;
      pass = ScenePass::MotionVectors;
   }
   game.scene_opened = true;
   return pass;
}

Math::float2 GetJitter(const DeviceData& data, Math::uint2)
{
   auto& game = *data.game;
   game.t2x_phase = -1;
   if ((game.sr_active && game.jitter) || force_jitter)
   {
      const uint32_t phase = game.frame % uint32_t(std::max(SR::GetJitterPhases(std::get<VkDevice>(data.device)), 1));
      return {SR::HaltonSequence(phase, 2), SR::HaltonSequence(phase, 3)};
   }
   if (!game.t2x || !game.t2x_history)
      return {};
   // Opposite to the sample offsets of SMAA.hlsl's subsample indices 1 and 2, (0.25, 0.25) and (-0.25, -0.25)
   game.t2x_phase = int(game.frame & 1);
   const float shift = (game.t2x_phase == 0 ? -0.25f : 0.25f);
   return {shift, shift};
}

// A scene capture's is smaller both ways. The game's own bars, outside of 16:9, leave the main view one full side.
bool IsMainViewViewport(const VkViewport& viewport, Math::uint2 size)
{
   // DXVK flips it: a negative height
   return std::abs(viewport.width - float(size.x)) < 1.f || std::abs(std::abs(viewport.height) - float(size.y)) < 1.f;
}

MV::Vulkan::DrawConstants FindConstants(const MV::Vulkan::DrawInfo& draw)
{
   const Shaders::DxvkBindings::Shader* shader = Shaders::DxvkBindings::Find(draw.vertex_shader_hash);
   if (!shader)
      return {};
   return DrawConstants::Find(shader->layout, [&](std::span<const uint32_t> registers, std::span<DrawConstants::Register> values) {
      return DB::Vulkan::ReadDxvkConstantsNow(draw.command_buffer, ShaderStage::Vertex, draw.vertex_shader_hash, registers, values);
   });
}

// Not by DLSS, whose presets don't read them
bool ReactiveMaskUsed(const DeviceData& data)
{
   if (!reactive_mask || !data.game->sr_active)
      return false;
   const SR::Type type = SR::GetActiveType(std::get<VkDevice>(data.device));
   return type == SR::Type::Fsr3 || type == SR::Type::Fsr4 || type == SR::Type::XeSS || type == SR::Type::LumaTaa;
}

bool CanFill(const DeviceData& data)
{
   const VkDevice device = std::get<VkDevice>(data.device);
   return DB::HasShader(device, "BL2_MotionVectorFill"_h) && DB::HasShader(device, "BL2_MotionVectorFillMasks"_h);
}

// The upscalers' depth and the camera's motion where no draw wrote its own, from the alpha of `source`: the scene or a copy of it
bool FillMotionVectors(VkCommandBuffer command_buffer, const MV::Vulkan::Scene& scene, const DB::Vulkan::Image& source, bool masks)
{
   const std::optional<Camera> camera = scene.camera ? MakeViewProjectionCamera(scene.camera->data(), /*row_vectors*/ true, METERS) : std::nullopt;
   if (!camera || !scene.has_marker || !scene.device_depth)
      return false;
   CB::MotionVectorFillConstants constants = {
      .jitter_ndc = {scene.jitter_ndc.x, -scene.jitter_ndc.y},
      // The view depth in the alpha is in the game's units
      .depth_from_view = {camera->view_to_clip[10] / camera->view_to_clip[11], float(camera->view_to_clip[14] / camera->view_to_clip[11] / METERS)},
      .reactive_scale = reactive_scale,
      .reactive_threshold = reactive_threshold,
   };
   const auto& reprojection = scene.reprojection.m;
   for (size_t row = 0; row < 4; row++)
      constants.reprojection[row] = {float(reprojection[row * 4]), float(reprojection[row * 4 + 1]), float(reprojection[row * 4 + 2]), float(reprojection[row * 4 + 3])};
   const std::array<DB::Vulkan::Image, 2> sources = {source, scene.mask_draws};
   Draw::Vulkan::ComputePass pass = {
      .name = "Motion Vector Fill",
      .shader = (masks ? "BL2_MotionVectorFillMasks"_h : "BL2_MotionVectorFill"_h),
      .inputs = {.sources = std::span(sources).first(masks ? 2 : 1), .constants = std::as_bytes(std::span(&constants, 1))},
      .outputs = {scene.texture, scene.device_depth},
      .groups = {(scene.size.x + 7) / 8, (scene.size.y + 7) / 8, 1},
   };
   if (masks)
   {
      pass.outputs[2] = scene.reactive;
      pass.outputs[3] = scene.transparency;
   }
#if DEVELOPMENT
   // Its outputs' slots
   constexpr uint32_t VIEW_SLOTS[] = {0, 0, 2, 3};
   if (mv_debug_view == Trace::DebugDraw::MV_VIEW_MOTION_VECTORS || (masks && mv_debug_view != Trace::DebugDraw::MV_VIEW_OFF))
      Trace::DebugDraw::ShowMvView(mv_debug_view, Trace::DebugDraw::PassTarget{.luma_pass = std::string(pass.name), .mode = Trace::DebugDraw::ViewMode::UnorderedAccess, .slot = VIEW_SLOTS[mv_debug_view]});
#endif
   return Draw::Vulkan::DispatchCompute(command_buffer, pass);
}

void FillMarkers(VkCommandBuffer command_buffer, DeviceData&, const MV::Vulkan::Scene& scene)
{
   if (const DB::Vulkan::Image target = DB::Vulkan::FindBoundTarget(command_buffer, 0); target && HasSize(target, scene.size))
   {
      FillMotionVectors(command_buffer, scene, target, /*masks*/ false);
   }
}

constexpr MV::Vulkan::Config MOTION_VECTORS = {
   .accept_scene = AcceptScene,
   .get_jitter = GetJitter,
   .accept_viewport = IsMainViewViewport,
   .camera_row_vectors = true,
   .accept_frame_camera = IsMainViewCamera,
   .find_constants = FindConstants,
   .reactive_mask_used = ReactiveMaskUsed,
   .fill_markers_before_blend = FillMarkers,
   // Particles and smoke, whose vertices are rewritten each frame, have the camera's motion only
   .mask_unmatched_blended = ReactiveMaskUsed,
   .can_fill = CanFill,
};

// The passes that are only composited draw without a depth test, into other targets or this one
void FindSceneTarget(const Call& call, const Tracking::Vulkan::CommandBuffer::State& state)
{
   auto& game = *call.device_data->game;
   if (!game.scene_opened || game.scene_done || game.scene_target || !call.draw || !state.targets.depth.view)
      return;
   const Tracking::Vulkan::Pipeline& pipeline = *state.pipelines[0];
   const bool dynamic = std::ranges::contains(pipeline.dynamic, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE);
   if (!(dynamic ? state.fixed.depth_stencil.depthTestEnable : pipeline.state.depth_stencil.depthTestEnable) || IsAlphaBlended(state))
      return;
   // The depth prepass has an 8 bit target bound, which is fp16 too once it's upgraded
   if (state.targets.colors[0].view->image->game_format != VK_FORMAT_UNDEFINED)
      return;
   const DB::Vulkan::Image target = DB::Vulkan::FindBoundTarget(call.command_buffer, 0);
   if (target && target.format == SCENE_FORMAT && target.samples == VK_SAMPLE_COUNT_1_BIT && HasSize(target, game.view_size))
      game.scene_target = target;
}

// DXVK can split the frame anywhere, and the image stays as it is: the next command buffer may not tell its layout
void KeepSceneLayout(VkCommandBuffer command_buffer)
{
   const auto* dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   const DeviceData* data = dispatch ? Devices::Find(dispatch->device) : nullptr;
   // DXVK's others, of uploads, are ended with it but run before it
   if (!data || !data->game || data->game->command_buffer != command_buffer || !data->game->scene_target)
      return;
   auto& game = *data->game;
   if (const auto* state = FindState(command_buffer))
      game.scene_layout = Tracking::Vulkan::FindLayout(*dispatch->objects, *state, game.scene_target.image, game.scene_target.range).value_or(game.scene_layout);
}

// Where it is once the game draws elsewhere
DB::Vulkan::Image GetSceneTarget(const Call& call)
{
   DB::Vulkan::Image target = call.device_data->game->scene_target;
   const auto* dispatch = Hooks::Vulkan::FindDeviceCached(call.command_buffer);
   const auto* state = FindState(call.command_buffer);
   if (!target || !state)
      return {};
   target.layout = Tracking::Vulkan::FindLayout(*dispatch->objects, *state, target.image, target.range).value_or(call.device_data->game->scene_layout);
   return target.layout != VK_IMAGE_LAYOUT_UNDEFINED ? target : DB::Vulkan::Image();
}

// The game's resolve of the scene, which most post passes read in its place
DB::Vulkan::Image FindSceneCopy(const Call& call, const DB::Vulkan::Image& scene)
{
   const VkExtent3D size = scene.GetSize();
   for (uint32_t slot = 0; slot < 8; slot++)
   {
      const DB::Vulkan::Image image = DB::Vulkan::FindDxvkImage(call.command_buffer, ShaderStage::Pixel, call.hashes[size_t(ShaderStage::Pixel)], slot);
      if (image && image.image != scene.image && image.format == SCENE_FORMAT && HasSize(image, {size.width, size.height}))
         return image;
   }
   return {};
}

// The camera, the depth and the motion vectors, for the upscaler and the frame generation
bool TagMotionInputs(const Call& call, const MV::Vulkan::Scene& scene)
{
   std::optional<Camera> camera = MakeViewProjectionCamera(scene.camera->data(), /*row_vectors*/ true, METERS);
   if (!camera)
      return false;
   camera->jitter_pixels = scene.jitter;
   camera->mvs_scale = {float(scene.size.x), float(scene.size.y)}; // They are UV deltas, previous minus current
   camera->camera_cut = !scene.has_previous_camera;
   const MV::Matrix44D reprojection = scene.reprojection.GetTransposed(); // For row vectors
   const MV::Matrix44D inverse = reprojection.GetInverted();
   if (std::ranges::all_of(inverse.m, [](double value) { return std::isfinite(value); }))
   {
      std::ranges::transform(reprojection.m, camera->clip_to_prev_clip, [](double value) { return float(value); });
      std::ranges::transform(inverse.m, camera->prev_clip_to_clip, [](double value) { return float(value); });
   }
   call.device_data->SetRenderResolution(scene.size, &*camera);
   DB::TagResource(call.command_buffer, DB::Scene::DEPTH, scene.device_depth);
   DB::TagResource(call.command_buffer, DB::Scene::MOTION_VECTORS, scene.texture);
   return true;
}

// DLAA, FSR, XeSS or Luma TAA on the jittered scene, back into it and into its copy: a post pass that draws onto the scene has it resolved again.
// False if it didn't draw: SMAA then does.
bool DrawUpscaler(const Call& call, const MV::Vulkan::Scene& scene, const DB::Vulkan::Image& target, const DB::Vulkan::Image& copy, bool masks)
{
   auto& game = *call.device_data->game;
   const auto exposure = DB::GetTexture(call.device, "bl2_exposure"_h, 1, 1, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
   const auto output = DB::GetTexture(call.device, "bl2_output"_h, scene.size.x, scene.size.y, SCENE_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT);
   if (!exposure || !output || !DB::HasShader(call.device, "BL2_CopyBack"_h) || (copy && (copy.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) == 0))
      return false;
   // Never an upscaler's own auto exposure. The adaptation is the last frame's: this one's tonemap comes later.
   const float value = std::clamp(game.exposure * cb_luma_global_settings.GameSettings.Exposure, 1e-5f, 65504.f); // Never 0, which they divide by
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "BL2_Exposure"_h, .custom = {.custom_data_3 = value}, .outputs = {*exposure}}))
      return false;
   DB::TagResource(call.command_buffer, DB::Sr::COLOR, copy ? copy : target);
   DB::TagResource(call.command_buffer, DB::Sr::OUTPUT, *output);
   DB::TagResource(call.command_buffer, DB::Sr::EXPOSURE, *exposure);
   if (masks)
   {
      DB::TagResource(call.command_buffer, DB::Sr::REACTIVE, scene.reactive);
      DB::TagResource(call.command_buffer, DB::Sr::TRANSPARENCY, scene.transparency);
   }
   // While the helper process starts there is no upscaler yet
   if (!SR::Draw(call.command_buffer, {.output_size = scene.size, .render_size = scene.size, .reset = !game.jitter || output->created || game.restart}))
      return false;
   call.device_data->MarkPass(PassMarker::Sr);
   const std::array<DB::Vulkan::Image, 1> sources = {*output};
   VkPipelineColorBlendAttachmentState rgb = Draw::Vulkan::OPAQUE_BLEND;
   rgb.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
   return Draw::Vulkan::DrawFullscreen(call.command_buffer, {
                                                               .name = "Upscaler Copy Back",
                                                               .vertex_shader = "Copy_VS"_h,
                                                               .pixel_shader = (copy ? "BL2_CopyBack"_h : "Copy_PS"_h),
                                                               .inputs = {.sources = sources},
                                                               .target = target,
                                                               .second_target = copy,
                                                               .blend = rgb,
                                                            });
}

// Before the first pass that reads the finished scene
void EndScene(const Call& call)
{
   auto& game = *call.device_data->game;
   if (!game.scene_opened || std::exchange(game.scene_done, true))
      return;
   MV::Vulkan::State* state = MV::Vulkan::GetState(call.device);
   const std::optional<MV::Vulkan::Scene> scene = state ? MV::Vulkan::EndScene(*state) : std::nullopt;
   if (!scene)
      return;
   const DB::Vulkan::Image target = GetSceneTarget(call);
   if (!target)
   {
      counters.scenes_without_target++;
      if (static bool warned = false; !std::exchange(warned, true))
      {
         Log::Warning("Borderlands 2: the scene's target {}, the frame is drawn without an upscaler", game.scene_target ? "is in an unknown layout" : "wasn't found");
      }
      return;
   }
   const bool masks = scene->mask_draws && scene->reactive && scene->transparency;
   if (!FillMotionVectors(call.command_buffer, *scene, target, masks))
      return;
   counters.scenes++;
   game.motion_vectors = scene->texture;
   if ((game.sr_active || game.generates) && TagMotionInputs(call, *scene) && game.sr_active)
   {
      game.sr_drawn = DrawUpscaler(call, *scene, target, FindSceneCopy(call, target), masks);
      counters.sr_draws += game.sr_drawn;
   }
}

DrawResult EndSceneAtPost(const Call& call)
{
   EndScene(call);
   return DrawResult::None;
}

// ---- Bloom ----

constexpr uint32_t BLOOM_BRIGHT_PASS[] = {ShaderKeys::BLOOM_BRIGHT_PASS.hash};
constexpr uint32_t FXAA[] = {ShaderKeys::FXAA.hash};
constexpr float BLOOM_SIGMAS[] = {1.5f, 2.f, 2.f, 2.f, 1.f, 1.f}; // The wider middle is a soft halo

// Its threshold is the area's own: 0.5 to 1.3 were seen
DrawResult ReadBloomThreshold(const Call& call)
{
   EndScene(call);
   constexpr uint32_t REGISTERS[] = {8, 9}; // GatherParams, BloomScaleAndThreshold
   std::array<float, 4> constants[std::size(REGISTERS)] = {};
   static std::atomic<uint32_t> misses = 0;
   if (!DB::Vulkan::ReadDxvkConstants(call.command_buffer, ShaderStage::Pixel, call.hashes[size_t(ShaderStage::Pixel)], REGISTERS, constants))
   {
      // The first ones are read some frames later
      if (++misses == 120)
         Log::Warning("Borderlands 2: the bloom's threshold can't be read, Luma's keeps its default");
   }
   else if (constants[0][0] == 4.f && constants[1][1] > 0.f && constants[1][1] < 100.f)
      call.device_data->game->bloom_threshold = constants[1][1];
   else if (static std::atomic<bool> warned = false; !warned.exchange(true))
      Log::Warning("Borderlands 2: the bloom's scale {} and threshold {} aren't as expected, Luma's keeps the last one", constants[0][0], constants[1][1]);
   return DrawResult::None;
}

// Core's pyramid from `scene`, which the tonemap reads and which it then has in place of the game's bloom: that one is clamped, and a quarter of the
// resolution. Without it the tonemap draws the game's.
void DrawBloom(const Call& call, const DB::Vulkan::Image& scene)
{
   if (luma_bloom_enable == 0.f)
      return;
   const VkExtent3D size = scene.GetSize();
   // Fireflies end here: only an upscaler has a history to hide them
   const auto source = DB::GetTexture(call.device, "bl2_bloom_source"_h, size.width, size.height, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
   if (!source || !Draw::KarisAverage(call.command_buffer, scene, *source))
      return;
   const float threshold = call.device_data->game->bloom_threshold;
   DB::Vulkan::Image bloom;
   if (Effects::Bloom::Vulkan::GeneratePyramid(call.command_buffer, *source, bloom,
          {.mip_count = uint32_t(std::size(BLOOM_SIGMAS)),
             .sigmas = BLOOM_SIGMAS,
             .threshold = threshold > 0.f ? threshold : 1.f,
             .prefilter_shader = "BL2_BloomPrefilter"_h}))
      DB::TagResource(call.command_buffer, "bl2_bloom"_h, bloom);
}

// ---- Anti-aliasing ----

// SMAA's predication from the view depth in the scene's alpha, which maps 1:1 only at the same size. Null, for a plain ULTRA, without it.
DB::Vulkan::Image DrawPredication(const Call& call, const DB::Vulkan::Image& scene, VkExtent3D size)
{
   const VkExtent3D scene_size = scene.GetSize();
   if (!smaa_predication || scene_size.width != size.width || scene_size.height != size.height)
      return {};
   const auto edges = DB::GetTexture(call.device, "bl2_predication"_h, size.width, size.height, VK_FORMAT_R16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
   if (!edges || !Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "BL2_DepthExtract"_h, .custom = {.custom_data_3 = smaa_predication_tolerance}, .inputs = {.sources = {&scene, 1}}, .outputs = {*edges}, .groups = {(size.width + 7) / 8, (size.height + 7) / 8, 1}}))
      return {};
   return *edges;
}

// On the tonemap's output, before the HUD: a snapshot of the target, then the last pass writes the target. Only RCAS after an upscaler.
void AntiAlias(const Call& call, const DB::Vulkan::Image& scene, const DB::Vulkan::Image& target)
{
   constexpr Effects::SMAA::Options SMAA_OPTIONS = {.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true};
   auto& game = *call.device_data->game;
   const bool smaa = smaa_enable && !game.sr_drawn;
   if (!smaa && rcas_sharpness <= 0.f)
      return;
   const VkExtent3D size = target.GetSize();
   const auto get = [&](uint64_t name) { return DB::GetTexture(call.device, name, size.width, size.height, target.format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT); };
   const auto snapshot = get("bl2_snapshot"_h);
   if (!snapshot || !Draw::Copy(call.command_buffer, target, *snapshot))
      return;
   DB::Vulkan::Image image = *snapshot;
   if (smaa)
   {
      const auto smaa_output = (rcas_sharpness > 0.f ? get("bl2_smaa"_h) : std::nullopt);
      const DB::Vulkan::Image output = (smaa_output ? DB::Vulkan::Image(*smaa_output) : target);
      const DB::Vulkan::Image predication = DrawPredication(call, scene, size);
      // Without this frame's motion vectors it's 1x, and the next one doesn't jitter
      if (game.t2x && game.motion_vectors && HasSize(game.motion_vectors, {size.width, size.height}))
      {
         game.t2x_resolved = Effects::SMAA::Vulkan::DrawT2x(call.command_buffer, image, output, {.velocity = game.motion_vectors, .subsample = float(game.t2x_phase + 1), .history_valid = game.t2x_history && !game.restart}, SMAA_OPTIONS, {}, predication);
         counters.smaa_t2x += game.t2x_resolved;
      }
      const bool drawn = game.t2x_resolved || Effects::SMAA::Vulkan::Draw(call.command_buffer, image, output, SMAA_OPTIONS, {}, predication);
      counters.smaa += drawn;
      if (drawn && smaa_output)
      {
         image = *smaa_output;
      }
   }
   if (rcas_sharpness > 0.f)
   {
      Effects::RCAS::Vulkan::Draw(call.command_buffer, image, target, rcas_sharpness);
   }
}

// The game's, which reads the scene before the tonemap does and whose output nothing reads
DrawResult SkipFXAA(const Call& call)
{
   EndScene(call);
   if (!call.device_data->game->sr_drawn && (!smaa_enable || !DB::HasShader(call.device, "SMAA_Edge_PS"_h)))
      return DrawResult::None;
   const DB::Vulkan::Image source = DB::Vulkan::FindDxvkImage(call.command_buffer, ShaderStage::Pixel, call.hashes[size_t(ShaderStage::Pixel)], 0);
   return source && source.image == call.device_data->game->scene ? DrawResult::Skip : DrawResult::None;
}

// ---- UI ----

// Not saved: a stuck "on" would look like a broken HUD
Settings::Value KeepDefault(const Settings::Setting& setting, const Settings::Value&)
{
   return setting.default_value;
}

// After the tonemap the HUD is all that is alpha blended or drawn onto the tonemap's target. What it draws to textures of its own comes before.
bool IsHiddenUI(const Call& call, const Tracking::Vulkan::CommandBuffer::State& state, VkImage target, uint32_t key)
{
   const auto& game = *call.device_data->game;
   if (!hide_gameplay_ui || game.graded == VK_NULL_HANDLE || key == ShaderKeys::FXAA.hash || std::ranges::contains(GetTonemaps(), key))
      return false;
   return IsAlphaBlended(state) || target == game.graded;
}

// ---- The frame ----

void EndFrame(Game::GameDeviceData& game)
{
   const bool restart = game.restart.exchange(false);
   game.presents = 0;
   game.graded = VK_NULL_HANDLE;
   game.scene_opened = false;
   game.scene_done = false;
   game.scene_target = {};
   game.scene_layout = VK_IMAGE_LAYOUT_UNDEFINED;
   game.motion_vectors = {};
   // The history restarts after any frame the upscaler didn't draw (menus, loading, just picked, its helper starting)
   game.jitter = std::exchange(game.sr_drawn, false) && !restart;
   game.sr_active = SR::IsActive();
   game.generates = FG::ShouldGenerate();
   // T2x runs on the upscalers' motion vectors and gives way to an upscaler
   game.t2x = smaa_enable && smaa_t2x && !game.sr_active;
   game.t2x_history = std::exchange(game.t2x_resolved, false) && game.t2x && !restart;
   game.t2x_phase = -1;
   game.frame++;
}

DrawResult OnDraw(const Call& call)
{
   auto& game = *call.device_data->game;
   const auto* state = call.draw ? FindState(call.command_buffer) : nullptr;
   const auto target = state && !state->targets.colors.empty() ? state->targets.colors[0].view : nullptr;
   if (!target || !target->image)
      return DrawResult::None;
   // DXVK's own at the end of the frame, one or more. The present itself is on another thread.
   if (target->image->swapchain != VK_NULL_HANDLE)
   {
      if (std::exchange(game.frame_open, false))
      {
         EndFrame(game);
      }
      return DrawResult::None;
   }
   const uint32_t key = Shaders::GetKeyHash(call.hashes[size_t(ShaderStage::Pixel)]);
   // DXVK's copies have no key
   if (key == 0)
      return DrawResult::None;
   // Minimized, DXVK draws nothing to the swapchain: what is left is an old frame's. The present thread is a few frames off at most.
   constexpr uint32_t MAX_PRESENTS = 8;
   if (game.presents > MAX_PRESENTS)
   {
      game.restart = true;
      EndFrame(game);
   }
   game.frame_open = true;
   game.command_buffer = call.command_buffer;
   FindSceneTarget(call, *state);
   if (!IsHiddenUI(call, *state, target->image->handle, key))
      return DrawResult::None;
   counters.hidden_ui++;
   return DrawResult::Skip;
}

// ---- The tonemap ----

// ImageAdjustments2.w, the gain before the curve. The constants of a permutation are all of those from c8 on: two more before it with a depth of field
// that isn't the plain one, and one more with grain.
float ReadExposure(const Call& call)
{
   constexpr uint32_t FIRST = 8;
   constexpr size_t MAX_COUNT = 16;
   const float last = call.device_data->game->exposure;
   const uint32_t hash = call.hashes[size_t(ShaderStage::Pixel)];
   const auto shader = std::ranges::find(ShaderKeys::REPLACED, Shaders::GetKeyHash(hash), &ShaderKeys::Shader::hash);
   const auto* translated = Shaders::DxvkBindings::Find(hash);
   if (shader == std::end(ShaderKeys::REPLACED) || !translated)
      return last;
   const std::string_view digits = shader->name.substr(std::string_view("Tonemap").size());
   if (digits[1] != '2') // Only the split curve reads it
      return 1.f;
   const uint32_t index = (digits[0] == '0' ? 1 : 3) + (digits[2] == '1' ? 1 : 0);
   std::array<uint32_t, MAX_COUNT> registers;
   std::array<std::array<float, 4>, MAX_COUNT> values;
   // Without their numbers (AMD) all of them have to be asked for
   const auto& unnamed = translated->layout.unnamed_constants;
   const uint32_t first = (unnamed ? 0 : index), count = (unnamed ? unnamed->count : 1);
   if (count > MAX_COUNT || index - first >= count)
      return last;
   for (uint32_t i = 0; i < count; i++)
      registers[i] = FIRST + first + i;
   if (!DB::Vulkan::ReadDxvkConstantsNow(call.command_buffer, ShaderStage::Pixel, hash, std::span(registers).first(count), std::span(values).first(count)))
      return last;
   const float gain = values[index - first][3];
   return gain > 0.f && gain < 100.f ? gain : last;
}

// The frame generation's image without the HUD
void DrawHudless(const Call& call, const DB::Vulkan::Image& target)
{
   const VkExtent3D size = target.GetSize();
   if (!HasSize(target, call.device_data->GetResolutions().output))
      return;
   const auto hudless = DB::GetTexture(call.device, DB::Fg::HUDLESS, size.width, size.height, target.format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   if (hudless && Draw::Copy(call.command_buffer, target, *hudless))
   {
      DB::TagResource(call.command_buffer, DB::Fg::HUDLESS);
      counters.hudless++;
   }
}

DrawResult Tonemap(const Call& call)
{
   EndScene(call);
   auto& game = *call.device_data->game;
   const DB::Vulkan::Image target = DB::Vulkan::FindBoundTarget(call.command_buffer, 0);
   const DB::Vulkan::Image scene = DB::Vulkan::FindDxvkImage(call.command_buffer, ShaderStage::Pixel, call.hashes[size_t(ShaderStage::Pixel)], 0);
   game.graded = target.image;
   if (target)
   {
      const VkExtent3D size = target.GetSize();
      game.view_size = {size.width, size.height};
   }
   game.scene = scene.image;
   if (game.sr_active)
   {
      game.exposure = ReadExposure(call);
   }
   if (!scene)
      return DrawResult::None;
   DrawBloom(call, scene);
   const bool antialiases = (smaa_enable && !game.sr_drawn) || rcas_sharpness > 0.f;
   if (!target || (!antialiases && !game.generates))
      return DrawResult::None;
   Draw::RunOriginal(call);
   AntiAlias(call, scene, target);
   if (game.generates)
   {
      DrawHudless(call, target);
   }
   return DrawResult::Replaced;
}

// On another thread than all of the above
void OnPresent(DeviceData& data, IDXGISwapChain*)
{
#if DEVELOPMENT
   if (!Trace::DebugDraw::ShowMvView(mv_debug_view))
      Settings::Set("MVDebugView", Trace::DebugDraw::MV_VIEW_OFF);
#endif
   auto& game = *data.game;
   game.presents++;
   const bool enabled = Settings::IsEnabled();
   if (!enabled)
   {
      game.restart = true;
   }
   // The upscaler's mip bias only while it antialiases, at the game's own size
   Resources::Samplers::SetLodBias(data.device, enabled && game.jitter ? SR::GetMipLODBias(1.f, 1.f) : 0.f);
   const bool t2x = smaa_enable && smaa_t2x;
   const bool wanted = enabled && (SR::IsActive() || FG::ShouldGenerate() || t2x || motion_vectors_alone || force_jitter);
   if (MV::Vulkan::State* const state = MV::Vulkan::GetState(std::get<VkDevice>(data.device)))
   {
      const bool was_active = MV::Vulkan::IsActive(*state);
      MV::Vulkan::EndFrame(*state, wanted);
      if (was_active && !wanted)
      {
         MV::Vulkan::ReleaseSceneResources(*state);
      }
   }
}

void OnInitSwapchain(DeviceData& data, IDXGISwapChain*, bool)
{
   data.game->restart = true;
}

// ---- Settings ----

using Settings::Range;
using Settings::Sources::Binding;

const Settings::Setting SETTINGS[] = {
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces the game's FXAA with SMAA (works with the game's Anti-aliasing setting on or off; not used with DLSS/FSR/XeSS or Luma TAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .source = Binding{&smaa_enable},
      .live = true,
   },
   {
      .key = "SMAAT2x",
      .label = "SMAA T2x",
      .tooltip = "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = false,
      .source = Binding{&smaa_t2x},
      .live = true,
   },
   {
      .key = "RCASSharpness",
      .label = "RCAS Sharpness",
      .tooltip = "Sharpening applied on top of anti-aliasing (0 = off).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&rcas_sharpness},
      .live = true,
   },
#if DEVELOPMENT
   {
      .key = "SMAAPredication",
      .label = "SMAA Predication",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&smaa_predication},
      .live = true,
   },
   {
      .key = "SMAAPredicationTolerance",
      .label = "SMAA Predication Tolerance",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 0.02f,
      .range = Range{0.002f, 0.2f},
      .format = "%.3f",
      .source = Binding{&smaa_predication_tolerance},
      .live = true,
   },
   {
      .key = "MVEnable",
      .label = "MV Enable",
      .tooltip = "Draws the motion vectors without an upscaler. The image must not change. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&motion_vectors_alone},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVForceJitter",
      .label = "MV Force Jitter",
      .tooltip = "The jitter without an upscaler. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&force_jitter},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVDebugView",
      .label = "MV Debug View",
      .tooltip = "Shows the motion vectors (absolute, in UV) or a mask's red channel through Core's debug draw. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = Trace::DebugDraw::MV_VIEW_OFF,
      .enum_labels = MV_VIEW_LABELS,
      .source = Binding{&mv_debug_view},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveMask",
      .label = "Reactive Mask",
      .tooltip = "FSR's, XeSS's and Luma TAA's masks from the alpha blended draws. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&reactive_mask},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveScale",
      .label = "Reactive Scale",
      .tooltip = "The blended draws' reactivity, scaled. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.f, 4.f},
      .format = "%.2f",
      .source = Binding{&reactive_scale},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveThreshold",
      .label = "Reactive Threshold",
      .tooltip = "Scaled reactivity under it is 0, over it 0.9. 0: the scaled reactivity itself. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 0.5f,
      .range = Range{0.f, 1.f},
      .format = "%.2f",
      .source = Binding{&reactive_threshold},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
   {
      .key = "HDRTonemap",
      .label = "HDR Tonemap",
      .tooltip = "Disable to compare with the vanilla SDR curve.",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.HDRTonemap},
      .live = true,
   },
   {
      .key = "Exposure",
      .label = "Exposure",
      .tooltip = "Overall image brightness (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Exposure},
      .live = true,
   },
   {
      .key = "Contrast",
      .label = "Contrast",
      .tooltip = "Overall image contrast, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Contrast},
      .live = true,
   },
   {
      .key = "Saturation",
      .label = "Saturation",
      .tooltip = "Color saturation, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Saturation},
      .live = true,
   },
   {
      .key = "HighlightsDesaturation",
      .label = "Highlights Desaturation",
      .tooltip = "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.HighlightsDesaturation},
      .live = true,
   },
   {
      .key = "LumaBloomEnable",
      .label = "Luma Bloom Enable",
      .tooltip = "Replaces the game's bloom with a wider, softer HDR bloom.",
      .category = "Bloom",
      .game_table = "Bloom",
      .default_value = true,
      .source = Binding{&luma_bloom_enable},
      .live = true,
   },
   {
      .key = "BloomIntensity",
      .label = "Bloom Intensity",
      .tooltip = "Bloom strength (1 = vanilla, 0 = none).",
      .category = "Bloom",
      .game_table = "Bloom",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.BloomIntensity},
      .live = true,
   },
   {
      .key = "VignetteIntensity",
      .label = "Vignette Intensity",
      .tooltip = "Scales the game's vignette darkening (1 = vanilla, 0 = none).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.VignetteIntensity},
      .live = true,
   },
   {
      .key = "VideoAutoHDREnable",
      .label = "Video AutoHDR",
      .tooltip = "Adds HDR highlights to pre-rendered videos (HDR only).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDREnable},
      .live = true,
   },
   {
      .key = "VideoAutoHDRBoost",
      .label = "Video HDR Boost",
      .tooltip = "Video highlight strength (0 = off).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 0.5f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDRBoost},
      .live = true,
   },
   {
      .key = "Dithering",
      .label = "Dithering",
      .tooltip = "Reduces gradient banding.",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.Dithering},
      .live = true,
   },
   {
      .key = "HideGameplayUI",
      .label = "Hide Gameplay UI",
      .tooltip = "Disables the in-game UI.",
      .category = "UI",
      .game_table = "UI",
      .default_value = false,
      .source = Binding{&hide_gameplay_ui},
      .live = true,
      .save_value = KeepDefault,
   },
};

using Reason = std::optional<std::string>;

Reason SmaaDisabled()
{
   return SR::IsActive() ? "Super Resolution replaces SMAA." : Reason();
}

Reason T2xDisabled()
{
   if (SR::IsActive())
      return "Super Resolution replaces SMAA T2x.";
   return smaa_enable ? Reason() : "Enable SMAA first.";
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "bl2_smaa", .setting = "SMAAEnable", .check = SmaaDisabled},
   {.id = "bl2_t2x", .setting = "SMAAT2x", .check = T2xDisabled},
   {.id = "bl2_bloom", .setting = "BloomIntensity", .check = [] { return luma_bloom_enable != 0.f ? Reason() : "Enable Luma Bloom first."; }},
   {.id = "bl2_video", .setting = "VideoAutoHDRBoost", .check = [] { return Settings::Get<bool>("VideoAutoHDREnable") ? Reason() : "Enable Video AutoHDR first."; }},
};

#if DEVELOPMENT
void DrawDevelopment(DeviceData& data)
{
   const Camera camera = data.GetFrameInfo().camera;
   UI::Widgets::Property("Camera", std::format("FOV {:.3f}, near {:.4f} m, far {:.1f} m", camera.vert_fov, camera.near_plane, camera.far_plane));
   if (MV::Vulkan::State* const state = MV::Vulkan::GetState(std::get<VkDevice>(data.device)))
   {
      const MV::Stats stats = MV::Vulkan::GetLastStats(*state);
      UI::Widgets::Property("Motion vectors", std::format("draws {}, matched {}, camera only {}, other camera {}, uncopied {}, jitter only {}, reactive {}", stats.motion_vector_draws, stats.matched, stats.camera_only, stats.other_camera, stats.uncopied, stats.jitter_draws, stats.reactive_draws));
   }
}
#endif

constexpr std::string_view DESCRIPTION =
   "Luma for \"Borderlands 2\" is developed by DristoforColumb and is open source and free.\n"
   "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, SMAA (with T2x), a new bloom and frame generation, plus 16x anisotropic filtering.\n"
   "It runs through DXVK (DirectX 9 -> Vulkan).\n"
   "DLSS, FSR, XeSS and frame generation require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.\n"
   "If you enjoy it, consider donating.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "MacLeod-Boynton hue emulation (RenoDX)", "SMAA (Iryoku)", "AMD FidelityFX (RCAS + FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS", "DXVK (DirectX 9 -> Vulkan, required)"};
constexpr Game::Link LINKS[] = {{"Buy DristoforColumb a Coffee on ko-fi", "https://ko-fi.com/dristoforcolumb"}, {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.name = "Borderlands 2", .version = "2.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS, .state = DevelopmentState::WorkInProgress});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);

   for (const ShaderKeys::Shader& shader : ShaderKeys::REPLACED)
      Shaders::Files::AddRedirect(shader.name, shader.GetHashes());

   Shaders::Files::AddCustom({.name = "BL2_BloomPrefilter", .file = "Luma_BL2_BloomPrefilter.hlsl", .target = "ps_5_0", .entry = "bloom_prefilter_ps"});
   Shaders::Files::AddCustom({.name = "BL2_DepthExtract", .file = "Luma_BL2_DepthExtract.hlsl", .target = "cs_5_0"});
   constexpr std::pair<std::string_view, std::string_view> WRITE_MASKS[] = {{"WRITE_MASKS", "1"}};
   Shaders::Files::AddCustom({.name = "BL2_MotionVectorFill", .file = "Luma_BL2_MotionVectorFill.hlsl", .target = "cs_5_0"});
   Shaders::Files::AddCustom({.name = "BL2_MotionVectorFillMasks", .file = "Luma_BL2_MotionVectorFill.hlsl", .target = "cs_5_0", .defines = WRITE_MASKS});
   Shaders::Files::AddCustom({.name = "BL2_CopyBack", .file = "Luma_BL2_CopyBack.hlsl", .target = "ps_5_0"});
   Shaders::Files::AddCustom({.name = "BL2_Exposure", .file = "Luma_BL2_Exposure.hlsl", .target = "cs_5_0"});
   for (const auto name : {"bl2_bloom", "bl2_bloom_source", "bl2_exposure", "bl2_output", "bl2_predication", "bl2_snapshot", "bl2_smaa"})
      DB::RegisterRuntimeTexture(name, DB::Invalidation::SwapchainResize | DB::Invalidation::RenderResolutionChange | DB::Invalidation::Idle);

   Effects::SMAA::SetFeatures({.morphological_edges = true, .edgeness_predication = true, .t2x = true, .t2x_uv_velocity = true});
   SetOptions({
      // The bright pass's constants, and those of the scene's draws as they are recorded
      .bindings = {.read_buffers = true, .track_uploads = true},
      .smaa = true,
      .bloom = true,
      .samplers = {.upgrade = true},
      .chains = {.mode = Resources::Chains::Mode::Direct},
      .patching = {.patch_sync = ClampUI},
      .swapchain = {.upgrade_buffer = true},
      // The canvas stays in gamma space: the HUD blends onto it after the tonemap, which pre-scales by game / UI paper white (UI draw type 2)
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .gamut_mapping = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = false},
      .fg = {.enable = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      // A message box would take the game's mouse
      .notifications = {.silent_asserts = true},
      .vulkan = {.upscalers = true},
      .supported_apis = {Api::Vulkan},
   });
   // The scene is already fp16. The tonemap and the HUD write an 8 bit target that is copied to the swapchain, the only HDR clip. The bloom's
   // RGBA16 UNORM targets stay: its passes rely on their clamp. DXVK gives each 8 bit render target sRGB views, used or not.
   using Resources::Upgrade::SizeFilters;
   Resources::Upgrade::SetRules({
      .formats = {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM},
      .srgb_views = true,
      // The game stays within 16:9 on other displays, unless its aspect ratio is unlocked
      .size_filters = SizeFilters::SwapchainResolution | SizeFilters::SwapchainAspectRatio | SizeFilters::CustomAspectRatio | SizeFilters::No1Px,
   });

   Effects::MotionVectors::Vulkan::AddEvents(MOTION_VECTORS);
   Events events = {.on_init_swapchain = OnInitSwapchain, .on_present = OnPresent};
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
#endif
   SetEvents(events);
   Vulkan::Events vulkan_events = {.on_shader_draw = {{BLOOM_BRIGHT_PASS, ReadBloomThreshold}, {FXAA, SkipFXAA}, {GetTonemaps(), Tonemap}}, .on_draw_or_dispatch = OnDraw, .on_end_command_buffer = KeepSceneLayout};
   for (const ShaderKeys::Shader& shader : ShaderKeys::SCENE_POST)
      vulkan_events.on_shader_draw.push_back({shader.GetHashes(), EndSceneAtPost});
   SetEvents(vulkan_events);

   Trace::RegisterCounter("scene.ended", &counters.scenes);
   Trace::RegisterCounter("scene.without_target", &counters.scenes_without_target);
   Trace::RegisterCounter("sr_draws", &counters.sr_draws);
   Trace::RegisterCounter("smaa", &counters.smaa);
   Trace::RegisterCounter("smaa.t2x_resolved", &counters.smaa_t2x);
   Trace::RegisterCounter("fg.hudless", &counters.hudless);
   Trace::RegisterCounter("ui.hidden_draws", &counters.hidden_ui);

#if DEVELOPMENT
   for (const ShaderKeys::Shader& shader : ShaderKeys::REPLACED)
      Shaders::Database::SetDebugName(shader.name, shader.GetHashes());
   for (const ShaderKeys::Shader& shader : ShaderKeys::SCENE_POST)
      Shaders::Database::SetDebugName(shader.name, shader.GetHashes());
   for (const ShaderKeys::Shader& shader : ShaderKeys::NAMED)
      Shaders::Database::SetDebugName(shader.name, shader.GetHashes());
   Shaders::Database::SetDebugName(ShaderKeys::UI_EMISSIVE.name, ShaderKeys::UI_EMISSIVE.GetHashes());
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
