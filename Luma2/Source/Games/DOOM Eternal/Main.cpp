#include "Luma.hpp"
#include "Draw/Draw.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/LowLatency/LowLatency.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderOutputClamp.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"
#include "Trace/DebugDraw.hpp"
#include "Trace/Trace.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "UI/UI.hpp"

#include "AmbientOcclusion.hpp"
#include "AoImages.hpp"
#include "Engine.hpp"
#include "PauseState.hpp"
#include "PostProcessQueue.hpp"
#include "RayPatch.hpp"
#include "RayPlan.hpp"
#include "RayVariables.hpp"
#include "ReflectionsBlur.hpp"
#include "ReflectionsOcclusion.hpp"
#include "SceneShaders.hpp"
#include "TaaInputs.hpp"
#include "Videos.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nvsdk_ngx_defs.h>
#include <safetyhook.hpp>

using namespace Luma;
using DoomEternal::AoFallback;
using DoomEternal::SrFallback;
using Game::DrawResult;
using Game::Vulkan::Call;
using Resources::Database::Vulkan::Image;

namespace DB = Resources::Database;
namespace FG = Effects::FG;
namespace SR = Effects::SR;

// Only where Core couldn't upgrade the post process' target: that one and the float image that Luma's shader writes in its place, which the final pass reads.
struct Canvas
{
   VkImage game = VK_NULL_HANDLE; // Has the vanilla picture. Follows the game's copies of it.
   Image image;
   VkCommandBuffer reader = VK_NULL_HANDLE; // The final pass'. A screenshot runs it twice there.
};

// The scene of a depth of field, whose copies from before and after it the reactive mask compares
struct BlurLayers
{
   uint64_t frame = 0;
   VkImage scene = VK_NULL_HANDLE;
   bool has_before = false;
   bool is_complete = false; // Has both
};

// The last one that was written
struct Reactivity
{
   uint64_t frame = 0; // 0: never
   uint32_t index = 0; // Of REACTIVITY_TEXTURES
};

struct Luma::Game::GameDeviceData
{
   std::mutex mutex; // The passes may be recorded on different threads
   std::optional<Canvas> canvas;
   std::optional<BlurLayers> blur_layers; // From the depth of field to the TAA
   Reactivity reactivity;
   DoomEternal::KeptView last_view; // Of the last TAA with frame generation

   DoomEternal::FullSizeGate full_size;
   DoomEternal::RenderScaleHold scale_hold;

   DoomEternal::UpscalerHistory upscaler_history;
   DoomEternal::UpscalerHistory generation_history; // Of the frames with frame generation's inputs
   std::atomic<bool> generates = false; // The frame's TAA had them, and its final pass hasn't drawn the image without the UI yet
   // For the overlay
   std::atomic<SrFallback> sr_fallback = SrFallback::None;
   std::atomic<SrFallback> hold_reason = SrFallback::None; // RenderScaleHold's
   std::atomic<bool> is_plain = false; // Luma drew the last frame without an upscaler
   std::atomic<int32_t> jitter_phase = -1;

   // Free in practice, as the engine records one occlusion at a time. Never with another lock that a draw can need.
   std::mutex occlusion_mutex;
   DoomEternal::AoState occlusion;
   uint32_t occlusion_waits = 0; // Frames without the geometry's ids, before that counts as a failure
   std::atomic<uint64_t> geo_ids_frame = 0; // Of the last copy
};

namespace {
constexpr std::string_view DESCRIPTION =
   "Luma for \"DOOM Eternal\". Work in progress.\n"
   "Adds HDR in place of the game's own, which must stay off in the video settings.\n"
   "Replaces TAA with DLSS, FSR 3/4, XeSS or Luma TAA. The game's own NVIDIA DLSS must stay off for that.\n"
   "Can replace Directional Occlusion with XeGTAO or GT-VBAO.\n"
   "Adds DLSS, FSR and XeSS frame generation.";
constexpr std::array<std::string_view, 9> CREDITS = {
   "Third Party:",
   "ImGui",
   "Luma Framework",
   "RenoDX (Ritsu)",
   "XeGTAO (Intel)",
   "GT-VBAO (Mirko Salm)",
   "AMD FidelityFX (RCAS + FSR)",
   "NVIDIA NGX (DLSS)",
   "Intel XeSS",
};
constexpr std::array<Game::Link, 1> LINKS = {{
   {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"},
}};

// Hashes of the Steam build 25216728, DOOMEternalx64vk.exe's. NVIDIA's and Intel's come before AMD's, if they differ.
constexpr uint32_t POST_PROCESS_CS[] = {0x0EBF1051, 0x73C460A8};
constexpr uint32_t FINAL_CS[] = {0x36EAB036};
constexpr uint32_t VIDEO[] = {0xE67752B1};
constexpr uint32_t VIDEO_ADDITIVE[] = {0xB07C082A};
// Copies an image as it is. The game brings the canvas to the final pass with it if it isn't in the image that one reads, and its alpha is Luma's mark.
constexpr uint32_t COPY_CS[] = {0xEAB8CEAD, 0x90A7615B, 0xD35C4B56};
// "doomhuntershield", drawn with SRC_ALPHA, INV_SRC_ALPHA. Its alpha goes to 1.1, which takes the scene away from what's behind it. The second row is DOOMSandBox64vk.exe's.
constexpr uint32_t HUNTER_SHIELD[] = {0x053271DC, 0x7FFFDAA7, 0xACB57F01, 0x2D80B243,
   0xF82AD6A2, 0xDE7C5AD2, 0x9ABF0CCB, 0x6E726679};

constexpr uint32_t TAA_PLAIN_CS[] = {0x46621C16, 0x06E5D9BB};
constexpr uint32_t TAA_IDS_CS[] = {0x83AC5FCA, 0x6B872615}; // With the geometry's ids, against ghosts
constexpr uint32_t NO_TAA_CS[] = {0x6A55AA44}; // In its place without anti-aliasing, and before the game's own DLSS
// The first and the last pass of the depth of field, without and with a near field
constexpr uint32_t REFRACTION_DOWNSAMPLE_CS[] = {0x69F99B0B, 0xB3D287C7};
constexpr uint32_t REFRACTION_DOWNSAMPLE_MIPS_CS[] = {0x7E8C0E2C, 0x6CCC649C}; // With all of the mips in one pass
constexpr uint32_t DOF_DOWNSAMPLE_CS[] = {0xADCDF5AC, 0xDA5F5B93};
constexpr uint32_t DOF_COMPOSITE_CS[] = {0xA241053D, 0x9F90AABE};
constexpr uint32_t TRACED_COMPOSITE_CS[] = {0xE0BE29F7, 0xE222EDBB}; // Adds the ray traced reflections to the opaque scene
constexpr uint32_t DEPTH_DOWNSAMPLE_CS[] = {0x10141B7F, 0xE107C3AA};
constexpr uint32_t VELOCITY_FILL_CS[] = {0xF5FCEACE, 0x1FEE4474}; // The camera's, where no object wrote its own
constexpr uint32_t AO_CS[] = {0xE16AF1A5, 0x84BF7890, 0x9CBF7A73}; // By quality
constexpr uint32_t AO_TEMPORAL_CS[] = {0x39ADDD18};

#if DEVELOPMENT
// As above, but the second row is DOOMSandBox64vk.exe's, which loads debug builds of the same shaders
constexpr uint32_t SANDBOX_POST_PROCESS_CS[] = {0xB6B36654, 0x249F8420};
constexpr uint32_t SANDBOX_FINAL_CS[] = {0xD5678188, 0xDBC3596D};
constexpr uint32_t SANDBOX_VIDEO[] = {0x44CAAAC9, 0x26EADAAC};
constexpr uint32_t TONEMAP_LUT_CS[] = {0x7EAD74D2, 0x81E955BC,
   0xEE0DC9E6, 0x8CDDC2E1}; // Only with the game's HDR
constexpr uint32_t EXPOSURE_CS[] = {0xC3D490BB,
   0x705BB84C, 0xCCCDAE52};
constexpr uint32_t SANDBOX_TAA_CS[] = {0x5D32680C, 0xD646EF02, 0x32D0A0B9, 0xFC546304};
constexpr uint32_t SANDBOX_NO_TAA_CS[] = {0x39FD14B1, 0x25BD8926};
constexpr uint32_t SANDBOX_AO_CS[] = {0x3DE5D7E5, 0xFCFF1070, 0xE00B13CA, 0x847A0B06, 0xD6F6F545, 0x857F45A1};
constexpr uint32_t SANDBOX_AO_TEMPORAL_CS[] = {0x650AC6A4, 0x707315D3};
constexpr uint32_t DEFERRED_COMPOSITE_CS[] = {0x338FAFC9, 0xD08C7194,
   0x5D2DDFE3, 0x88CCF319};
constexpr uint32_t SANDBOX_TRACED_COMPOSITE_CS[] = {0x99B6CBDB, 0xCB5CFFD7};
constexpr uint32_t REFLECTIONS_UPSCALE_CS[] = {0x06FB8A5E, 0x183A1059,
   0xD82962AC, 0x12428355};
constexpr uint32_t MOTION_BLUR_CS[] = {0x9CE4C900,
   0x7FD30068, 0x23574E08};
constexpr uint32_t SCREENSHOT[] = {0x61060496,
   0x973FDC0A, 0xD0D1ED2A};
#endif

// Presents since the last draw
constexpr uint32_t RECENT_PRESENTS = 3;
std::atomic<bool> scene_has_taa = false; // Whether the last scene had the game's TAA. Stays while none is drawn.
std::atomic<uint32_t> last_tonemap = UINT32_MAX / 2, last_video = UINT32_MAX / 2, last_taa = UINT32_MAX / 2, last_no_taa = UINT32_MAX / 2, last_traced = UINT32_MAX / 2, last_occlusion = UINT32_MAX / 2;

constexpr uint32_t POST_PROCESS_TARGET = 18, FINAL_CANVAS = 3, COPY_SOURCE = 1, COPY_TARGET = 2, DOF_SCENE = 1, DOF_TARGET = 2; // All in set 1
constexpr uint32_t POST_PROCESS_EXPOSURE = 6; // In set 0
constexpr size_t TONE_MAP_PARMS = 6; // Of the constants in set 1

// The post process' own: Luma draws the upscaler's from it in the next frame
struct SceneExposure
{
   Image automatic;
   Math::float4 tone_map_parms;
};

// Of all devices: the game's images leave it when they are destroyed
struct
{
   std::mutex mutex;
   DoomEternal::ExposureHistory<SceneExposure> history;
} exposures;

// The scene's R11G11B10_FLOAT kept no negative values. NaN gives 0 too: in the scene it would spread through the TAA's history and the bloom. This limits
// what is blended: what the blending leaves is CleanScene's.
std::optional<std::vector<uint8_t>> PatchScene(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   const uint32_t outputs = stage == ShaderStage::Pixel ? DoomEternal::GetSceneOutputs(hash) : 0;
   if (outputs == 0)
      return std::nullopt;
   using Shaders::Patching::OutputClamp;
   std::optional<std::vector<uint8_t>> floored = Shaders::Patching::ClampOutput0(code, OutputClamp::Floor, 0xF, outputs);
   if (floored && std::ranges::contains(HUNTER_SHIELD, hash))
   {
      if (auto limited = Shaders::Patching::ClampOutput0(*floored, OutputClamp::Saturate, 0x8))
         return limited;
   }
   return floored;
}

// ---- Super resolution, in place of the game's TAA ----

constexpr float REACTIVE_SCALE = 1.f, REACTIVE_THRESHOLD = 0.2f; // AMD's defaults
constexpr float REACTIVE_CHANGE = 0.05f; // Since the previous frame. Without it static glass and lamps lose their history.
#if DEVELOPMENT
int32_t ReactiveMask = 1; // 0 or 1
float ReactiveScale = REACTIVE_SCALE;
float ReactiveThreshold = REACTIVE_THRESHOLD;
float ReactiveChange = REACTIVE_CHANGE;
int32_t MvDebugView = Trace::DebugDraw::MV_VIEW_OFF;
constexpr int32_t MV_VIEW_REACTIVE = Trace::DebugDraw::MV_VIEW_FIRST_MASK;
constexpr std::array<std::string_view, 3> MV_VIEW_LABELS = {"Off", "Motion Vectors", "Reactive Mask"};
#else
constexpr int32_t ReactiveMask = 1;
constexpr float ReactiveScale = REACTIVE_SCALE;
constexpr float ReactiveThreshold = REACTIVE_THRESHOLD;
constexpr float ReactiveChange = REACTIVE_CHANGE;
#endif

// What the reactive mask compares with in the next frame
constexpr std::array<uint64_t, 2> REACTIVITY_TEXTURES = {"doom_eternal_reactivity_even"_h, "doom_eternal_reactivity_odd"_h};
constexpr uint64_t BEFORE_BLUR = "doom_eternal_before_blur"_h, AFTER_BLUR = "doom_eternal_after_blur"_h;

// For the overlay and the dev values
struct
{
   std::atomic<uint32_t> upscaled = 0;
   std::atomic<uint32_t> fallback = 0; // With an upscaler that didn't draw
   std::atomic<uint32_t> plain = 0; // Upscaled by Luma without one, as the game's passes can't draw a smaller scene
   std::atomic<uint32_t> resets = 0;
   std::atomic<uint32_t> blurred = 0; // With a depth of field and a mask
   std::atomic<uint32_t> late_blurs = 0; // Of these, recorded before the frame's own depth of field: with the last one's
} sr_frames;

Math::uint2 GetSize2D(const Image& image)
{
   const VkExtent3D size = image.GetSize();
   return {size.width, size.height};
}

std::array<uint32_t, 3> GetGroups(Math::uint2 size)
{
   return {(size.x + 7) / 8, (size.y + 7) / 8, 1};
}

std::optional<DB::Vulkan::Texture> GetTexture(VkDevice device, uint64_t name, Math::uint2 size, VkFormat format)
{
   auto texture = DB::GetTexture(device, name, size.x, size.y, format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
   static std::atomic<bool> is_logged = false;
   if (!texture && !is_logged.exchange(true))
      Log::Warning("DOOM Eternal: no texture 0x{:X} of {}x{}, format {}: what draws with it is off", name, size.x, size.y, uint32_t(format));
   return texture;
}

Image FindLumaImage(VkDevice device, uint64_t name)
{
   const auto texture = DB::FindTexture(device, name);
   return texture ? Image(*texture) : Image();
}

template <typename Value>
bool ReadConstants(const Call& call, uint32_t set, Value* value)
{
   return DB::Vulkan::ReadBoundCBuffer(call.command_buffer, ShaderStage::Compute, set, 0, std::as_writable_bytes(std::span(value, 1)));
}

uint64_t GetFrame(const Call& call)
{
   return call.device_data->GetFrameInfo().timing.frame_index;
}

// DLSS gets none
bool UsesMask(VkDevice device)
{
   const SR::Type type = SR::GetActiveType(device);
   return ReactiveMask != 0 && type != SR::Type::None && type != SR::Type::Dlss;
}

// With DLSS too while the debug view shows it
bool DrawsMask(VkDevice device)
{
#if DEVELOPMENT
   if (MvDebugView == MV_VIEW_REACTIVE && ReactiveMask != 0 && SR::GetActiveType(device) == SR::Type::Dlss)
      return true;
#endif
   return UsesMask(device);
}

#if DEVELOPMENT
// Before the passes that write the textures
void ShowDebugView(bool draws_mask)
{
   using Trace::DebugDraw::PassTarget;
   using Trace::DebugDraw::ViewMode;
   std::optional<PassTarget> target;
   if (MvDebugView == Trace::DebugDraw::MV_VIEW_MOTION_VECTORS)
      target = PassTarget{.luma_pass = "DoomEternal_SRInputs", .mode = ViewMode::UnorderedAccess, .slot = 0};
   else if (MvDebugView == MV_VIEW_REACTIVE && draws_mask)
      target = PassTarget{.luma_pass = "DoomEternal_SRMask", .mode = ViewMode::UnorderedAccess, .slot = 0};
   Trace::DebugDraw::ShowMvView(MvDebugView, target);
}
#endif

float RenderScale = 1.f;

// ---- Frame generation ----

#if DEVELOPMENT
int32_t WaitAtFrameStart = 1; // 0 or 1
#endif

struct
{
   std::atomic<bool> can_run = false; // In this session: the device was made for a provider
   std::optional<DoomEternal::PostProcessQueueCode> queue; // From the first such device on
   safetyhook::InlineHook choose_queue;
   DoomEternal::HeldVariable<int32_t> async_post_process; // By the thread that makes the device, then by the hook, or at the present without it
   DoomEternal::PauseLocation pause; // From the first device on
   // For the overlay and the dev values
   std::atomic<bool> has_inputs = false; // Of the last TAA
   std::atomic<uint32_t> hudless_frames = 0;
   std::atomic<uint32_t> ui_alpha_frames = 0;
   std::atomic<uint32_t> camera_misses = 0; // Frames without the camera's matrices
   std::atomic<uint32_t> camera_restarts = 0; // Frames whose last view isn't known: as if the camera stood still
   std::atomic<uint32_t> frame_starts = 0;
} frame_generation;

// Turned on during a session, it only starts with the next one: until then nothing would read its images
bool CanGenerate()
{
   return frame_generation.can_run && FG::ShouldGenerate();
}

// Before each frame that the engine draws, in its render thread or a job, one call after another. Held for the whole session: one present from the queue without
// graphics ends frame generation until the game restarts.
void OnChoosePostProcessQueue(std::byte* backend, int32_t kind)
{
   DoomEternal::HoldPostProcessQueue(*frame_generation.queue, frame_generation.can_run, &frame_generation.async_post_process);
   frame_generation.choose_queue.unsafe_call<void>(backend, kind);
}

// On the engine's main thread, right before it reads the input
void OnFrameStart()
{
   frame_generation.frame_starts++;
#if DEVELOPMENT
   if (WaitAtFrameStart == 0)
      return;
#endif
   Effects::LowLatency::StartGameFrame();
}

// The engine's variable now, -1: not known
int32_t GetAsyncPostProcess()
{
   const int32_t* const value = frame_generation.queue ? DoomEternal::GetVariableValue<int32_t>(frame_generation.queue->async_post_process) : nullptr;
   return value && DoomEternal::IsVariable(value) ? *value : -1;
}

// ---- Ray traced reflections ----

int32_t FullSizeReflections = 0; // 0 or 1. Also without screen space reflections and the ambient occlusion on them.
int32_t RoughReflections = 0; // 0 or 1, only with full size reflections. Also blurs them.
#if DEVELOPMENT
int32_t RTRayJitter = 1, RTRayOffset = 1; // 0 or 1
#else
constexpr int32_t RTRayJitter = 1, RTRayOffset = 1;
#endif

struct
{
   std::optional<DoomEternal::RayVariablesCode> variables; // From Init on
   std::atomic<bool> is_patched = false; // The rays that the game traces at the full size
   // Only at the present
   DoomEternal::HeldVariable<int32_t> upscale_quality;
   DoomEternal::HeldVariable<int32_t> ssr;
   DoomEternal::HeldVariable<float> lod_bias;
   DoomEternal::HeldVariable<float> min_smoothness;
   // For the overlay and the dev values
   std::atomic<uint32_t> changes = 0; // RayChange
   std::atomic<bool> is_full_size = false;
   std::atomic<bool> blurs = false;
   std::atomic<float> smoothness_limit = 0.f; // The engine's, from the next frame on
   std::atomic<uint32_t> blurred = 0, undimmed = 0; // Composites
} rays;

std::optional<std::vector<uint32_t>> PatchRays(uint32_t hash, std::span<const uint32_t> code)
{
   std::optional<std::vector<uint32_t>> patched = DoomEternal::PatchRays(hash, code);
   if (std::ranges::contains(DoomEternal::FULL_RAY_SHADERS, hash))
   {
      rays.is_patched = patched.has_value();
      if (!patched)
         Log::Warning("DOOM Eternal: the shader of the reflections' rays (0x{:08X}) isn't as expected, so there are no Reflections on Rough Surfaces", hash);
   }
   return patched;
}

// At the present: the engine records no frame then
void UpdateRays()
{
   if (!rays.variables)
      return;
   const DoomEternal::RayPlan plan = DoomEternal::MakeRayPlan({
      .is_traced = last_traced < RECENT_PRESENTS && Settings::IsEnabled(),
      .can_patch = rays.is_patched,
      .full_size = FullSizeReflections != 0,
      .rough = RoughReflections != 0,
   });
   uint32_t changes = 0;
   if (plan.full_size && rays.is_patched)
      changes = (RTRayJitter != 0 ? DoomEternal::RAY_CHANGE_JITTER : 0u) | (RTRayOffset != 0 ? DoomEternal::RAY_CHANGE_OFFSET : 0u) | (plan.rough ? DoomEternal::RAY_CHANGE_DISTANCE : 0u);
   rays.changes = changes;
   rays.is_full_size = plan.full_size;
   rays.blurs = plan.rough;
   const auto hold = [](bool is_held) { return [is_held](int32_t) { return is_held ? std::optional(0) : std::nullopt; }; };
   rays.upscale_quality.Update(DoomEternal::GetVariableValue<int32_t>(rays.variables->upscale_quality), hold(plan.full_size));
   rays.ssr.Update(DoomEternal::GetVariableValue<int32_t>(rays.variables->ssr), hold(plan.full_size));
   rays.lod_bias.Update(DoomEternal::GetVariableValue<float>(rays.variables->lod_bias), [changes](float players) { return changes != 0 ? std::optional(DoomEternal::MarkRays(players, changes)) : std::nullopt; });
   // What is below it has only the probes' reflections, and right above it theirs weigh the most
   rays.min_smoothness.Update(DoomEternal::GetVariableValue<float>(rays.variables->min_smoothness), [&plan](float players) { return plan.rough ? std::optional(DoomEternal::GetMinSmoothness(players)) : std::nullopt; });
   if (const float* const limit = DoomEternal::GetVariableValue<float>(rays.variables->min_smoothness); limit && DoomEternal::IsVariable(limit))
      rays.smoothness_limit = *limit;
}

struct
{
   DoomEternal::RenderScale scale; // What the engine renders at
   bool is_available = false; // From Init on
   safetyhook::InlineHook update;
   safetyhook::InlineHook change_mode;
   safetyhook::InlineHook get_ratio;
   DoomEternal::WriteBaseSize refresh = nullptr;
   std::atomic<Math::uint2> rendered; // Of the last scene
   safetyhook::InlineHook update_samplers;
   std::byte* const* lod_bias = nullptr; // LodBiasCode's
   std::atomic<float> lod_bias_offset = 0.f; // Luma's part of the last one
   DoomEternal::BloomSize bloom;
   safetyhook::InlineHook compare_images;
   safetyhook::InlineHook compare_target;
   safetyhook::InlineHook resize_target;
   std::atomic<uint32_t> bloom_resizes = 0; // Comparisons of the bloom's targets that found another size
} scaling;

void OnUpdateBaseSize()
{
   scaling.update.unsafe_call<void>();
   scaling.scale.Apply();
}

void OnChangeMode()
{
   scaling.change_mode.unsafe_call<void>();
   scaling.scale.Apply();
}

float OnGetBaseRatio(void* render_system)
{
   const std::optional<float> ratio = scaling.scale.GetRatio();
   return ratio ? *ratio : scaling.get_ratio.unsafe_call<float>(render_system);
}

void OnUpdateSamplers(void* samplers, const void* view)
{
   const auto update = [&] { scaling.update_samplers.unsafe_call<void>(samplers, view); };
   const float offset = DoomEternal::GetLodBiasOffset(scaling.scale.GetRatio());
   float* const bias = offset != 0.f ? DoomEternal::GetLodBias(scaling.lod_bias) : nullptr;
   scaling.lod_bias_offset = bias ? offset : 0.f;
   if (bias)
      DoomEternal::RunWithOffset(*bias, offset, update);
   else
      update();
}

bool OnCompareImages(const int32_t* base, const int32_t* output)
{
   scaling.bloom.Begin(scaling.scale, output);
   return scaling.compare_images.unsafe_call<bool>(base, output);
}

bool OnCompareTarget(void* target, int32_t width, int32_t height, int32_t depth)
{
   const std::optional<Math::uint2> size = scaling.bloom.GetSize(target);
   if (!size)
      return scaling.compare_target.unsafe_call<bool>(target, width, height, depth);
   const bool is_other = scaling.compare_target.unsafe_call<bool>(target, int32_t(size->x), int32_t(size->y), depth);
   scaling.bloom_resizes += is_other;
   return is_other;
}

void OnResizeTarget(void* target, int32_t width, int32_t height, int32_t depth)
{
   const Math::uint2 size = scaling.bloom.GetSize(target).value_or(Math::uint2{uint32_t(width), uint32_t(height)});
   scaling.resize_target.unsafe_call<void>(target, int32_t(size.x), int32_t(size.y), depth);
}

// At the present, the only place that asks the engine for another size
void UpdateRenderScale(DeviceData& device_data)
{
   auto& game = *device_data.game;
   const DoomEternal::RenderScaleHold::Choice choice = {.scale = RenderScale, .upscaler = int32_t(SR::GetRuntimeInfo().active_provider), .output = device_data.GetResolutions().output};
   SrFallback hold_reason;
   {
      const std::scoped_lock lock(game.mutex);
      game.scale_hold.Update(choice);
      hold_reason = game.scale_hold.GetReason();
   }
   game.hold_reason = hold_reason;
   const bool is_held = hold_reason != SrFallback::None;
   static bool logged = false;
   if (is_held && !logged)
   {
      logged = true;
      Log::Warning("DOOM Eternal: Render Scale is held at 100%, the upscaler kept failing at {:.0f}% because of: {}", choice.scale * 100.f, DoomEternal::SR_FALLBACK_NAMES[size_t(hold_reason)]);
   }
   const float wanted = DoomEternal::GetWantedScale(choice.scale, {.is_available = scaling.is_available, .is_enabled = Settings::IsEnabled(), .is_upscaling = SR::IsActive(), .has_taa = scene_has_taa, .is_held = is_held});
   if (!scaling.scale.Ask(wanted))
      return;
   {
      const std::scoped_lock lock(game.mutex);
      game.full_size.Expect();
   }
   scaling.refresh(); // Takes the engine's lock, so none of Luma's here
}

// The engine's resolution scale moves every image between 100% and 70.7% of the base size, unless its limits say otherwise
safetyhook::InlineHook scale_limits;

// On each frame, so the game has its own again once neither an upscaler nor frame generation is active
void OnSetScaleLimits(void* scale, float minimum, float maximum)
{
   const bool is_held = (scene_has_taa && (SR::IsActive() || CanGenerate())) || scaling.scale.GetRatio();
   scale_limits.unsafe_call<void>(scale, DoomEternal::GetMinimumScale(minimum, maximum, is_held), maximum);
}

struct TaaImages
{
   Image depth;
   Image opaque; // Null without the TAA
   Image velocity;
   Image scene;
   Image motion_blur; // The first target
   Image target; // The last target
};

// Of the game's TAA, or of what it runs in its place
std::optional<TaaImages> FindTaaImages(const Call& call)
{
   const uint32_t hash = call.hashes[size_t(ShaderStage::Compute)];
   const bool is_taa = !std::ranges::contains(NO_TAA_CS, hash);
   const auto find = [&call](uint32_t set, uint32_t binding) { return DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, set, binding); };
   // With the geometry's ids and the ghosting mask in between. The mask stays as it is: it only makes the game's TAA leave out the history of a pixel, for the
   // first frame after an upscaler.
   const bool has_ids = std::ranges::contains(TAA_IDS_CS, hash);
   TaaImages images = {.depth = find(0, is_taa ? 3 : 2), .opaque = is_taa ? find(0, 4) : Image(), .velocity = find(1, 1), .scene = find(1, 2), .motion_blur = find(1, has_ids ? 4 : 3), .target = find(1, has_ids ? 8 : (is_taa ? 5 : 4))};
   for (const Image* image : {&images.depth, &images.opaque, &images.velocity, &images.scene, &images.motion_blur, &images.target})
   {
      const bool is_needed = is_taa || image != &images.opaque;
      if (is_needed && (!*image || image->samples != VK_SAMPLE_COUNT_1_BIT))
         return std::nullopt;
   }
   images.depth.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   return images;
}

// What the upscaler reads in one size, what the game's TAA writes in the other. The opaque scene is in the first pixels of an image that always has the
// output's size, as the motion blur writes into it later.
bool HaveSizes(const TaaImages& images, Math::uint2 render_size, Math::uint2 output_size)
{
   const auto has = [](Math::uint2 size) { return [size](const Image* image) { return GetSize2D(*image) == size; }; };
   return std::ranges::all_of(std::array{&images.depth, &images.velocity, &images.scene}, has(render_size)) && std::ranges::all_of(std::array{&images.opaque, &images.motion_blur, &images.target}, has(output_size));
}

bool DrawMotionBlurInput(const Call& call, const TaaImages& images, const DoomEternal::TaaInputs& constants)
{
   const std::array<Image, 2> sources = {images.depth, images.velocity};
   return Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DoomEternal_SRMotionBlur"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {images.motion_blur}, .groups = GetGroups(GetSize2D(images.motion_blur))});
}

// In place of the game's TAA, or of what it runs without one, when the scene is smaller than its target and no upscaler draws it. False: the game's draws.
bool UpscalePlainly(const Call& call, const TaaImages& images)
{
   const Math::uint2 size = GetSize2D(images.scene), output_size = GetSize2D(images.target);
   if (!scaling.scale.IsLumas() || !DoomEternal::IsSmallScene(size, output_size))
      return false;
   DoomEternal::TaaInputs constants = {};
   bool has_view = false;
   if (images.opaque)
   {
      has_view = ReadConstants(call, 0, &constants.view);
   }
   else
   {
      DoomEternal::NoTaaView view;
      has_view = ReadConstants(call, 0, &view);
      if (has_view)
         constants.view = DoomEternal::GetTaaView(view);
   }
   constants.instance.tex_size = DoomEternal::GetTexSize(output_size);
   constants.render_size = {float(size.x), float(size.y)};
   // Even without the motion blur's input it's the whole picture, which the game's isn't
   if (has_view)
      DrawMotionBlurInput(call, images, constants);
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DoomEternal_SRUpscale"_h, .inputs = {.sources = {&images.scene, 1}, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {images.target}, .groups = GetGroups(output_size)}))
      return false;
   sr_frames.plain++;
   return true;
}

// What the game's R11G11B10_FLOAT couldn't hold, in place. Without the pass the scene stays as it is.
void CleanScene(const Call& call, const Image& scene)
{
   Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DoomEternal_SRScene"_h, .outputs = {scene}, .groups = GetGroups(GetSize2D(scene))});
}

// FSR's, XeSS's and Luma TAA's. Null if it couldn't be drawn.
Image DrawReactiveMask(const Call& call, const TaaImages& images, DoomEternal::TaaInputs constants, const Image& exposure, const Image& motion_vectors)
{
   auto& game = *call.device_data->game;
   const uint64_t frame = GetFrame(call);
   const Math::uint2 size = GetSize2D(images.scene);
   Reactivity last;
   std::optional<BlurLayers> layers;
   {
      const std::scoped_lock lock(game.mutex);
      last = game.reactivity;
      layers = std::exchange(game.blur_layers, std::nullopt);
   }
   const uint32_t index = last.index ^ 1;
   const auto mask = GetTexture(call.device, "doom_eternal_reactive"_h, size, VK_FORMAT_R8_UNORM);
   const auto reactivity = GetTexture(call.device, REACTIVITY_TEXTURES[index], size, VK_FORMAT_R8_UNORM);
   const auto previous = GetTexture(call.device, REACTIVITY_TEXTURES[index ^ 1], size, VK_FORMAT_R8_UNORM);
   if (!mask || !reactivity || !previous)
      return {};
   constants.reactive_scale = ReactiveScale;
   constants.reactive_threshold = ReactiveThreshold;
   constants.reactive_change = ReactiveChange;
   constants.has_reactivity = !DoomEternal::IsHistoryLost(last.frame, frame) && !previous->created ? 1.f : 0.f;
   std::array<Image, 9> sources = {images.depth, images.velocity, images.scene, images.opaque, exposure, *previous, motion_vectors, images.opaque, images.opaque};
   // Its frame may be another one: jobs record the depth of field, maybe after the TAA
   if (layers && layers->scene == images.scene.image && layers->frame + 1 >= frame)
   {
      const Image before = FindLumaImage(call.device, BEFORE_BLUR), after = FindLumaImage(call.device, AFTER_BLUR);
      if (layers->is_complete && before && after && GetSize2D(before) == size && GetSize2D(after) == size)
      {
         sources[7] = before;
         sources[8] = after;
         constants.has_blur_layers = 1.f;
      }
      else
      {
         // The blur isn't a transparent. Without the copies nothing is one, as the upscalers restart when the mask comes and goes.
         sources[2] = images.opaque;
      }
      sr_frames.blurred++;
      sr_frames.late_blurs += layers->frame != frame;
   }
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DoomEternal_SRMask"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {*mask, *reactivity}, .groups = GetGroups(size)}))
      return {};
   const std::scoped_lock lock(game.mutex);
   game.reactivity = {.frame = frame, .index = index};
   return *mask;
}

// The upscaler's exposure, on the queue that reads it, from the game's own image of the last frame. Null without one.
Image DrawExposure(const Call& call)
{
   std::optional<SceneExposure> last;
   {
      const std::scoped_lock lock(exposures.mutex);
      last = exposures.history.Find(GetFrame(call));
   }
   const auto [dispatch, recorded] = Tracking::Vulkan::FindCommandBuffer(call.command_buffer);
   if (!last || !recorded)
      return {};
   Image source = last->automatic;
   source.layout = Tracking::Vulkan::FindLayout(*dispatch->objects, recorded->state, source.image, source.range).value_or(source.layout);
   const auto exposure = GetTexture(call.device, "doom_eternal_exposure"_h, {1, 1}, VK_FORMAT_R32_SFLOAT);
   const bool drew = exposure && Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DoomEternal_SRExposure"_h, .inputs = {.sources = {&source, 1}, .constants = std::as_bytes(std::span(&last->tone_map_parms, 1))}, .outputs = {*exposure}});
   return drew ? Image(*exposure) : Image();
}

// What the composite reads in place of its own images. Each step takes what the one before it drew.
struct CompositeImages
{
   Image reflections;
   Image mask;
   Image occlusion;
};

Image FindCompositeImage(const Call& call, uint32_t set, uint32_t binding)
{
   const Image image = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, set, binding);
   return image && image.samples == VK_SAMPLE_COUNT_1_BIT ? image : Image();
}

// In the order of BlurImage, after the composite's own
constexpr std::array<uint64_t, size_t(DoomEternal::BlurImage::Count) - DoomEternal::BLUR_SOURCES.size()> BLUR_TEXTURES = {"doom_eternal_blur_signal"_h, "doom_eternal_blur_surfaces"_h, "doom_eternal_blur_planes"_h, "doom_eternal_blurred_reflections"_h, "doom_eternal_blurred_mask"_h, "doom_eternal_undimmed_occlusion"_h, "doom_eternal_blur_small_signal_0"_h, "doom_eternal_blur_small_signal_1"_h, "doom_eternal_blur_small_surfaces"_h, "doom_eternal_blur_small_planes"_h};
constexpr std::array<uint64_t, 5> BLUR_SHADERS = {"DoomEternal_ReflectionsBlurPrepare"_h, "DoomEternal_ReflectionsBlurShrink"_h, "DoomEternal_ReflectionsBlur"_h, "DoomEternal_ReflectionsBlurResolve"_h, "DoomEternal_ReflectionsBlurResolveUndimmed"_h}; // BlurShader

// By the roughness of the surfaces and the distances in the reflections' alpha. `undims`: with the occlusion off them. The images stay the same if anything is
// missing.
void BlurReflections(const Call& call, bool undims, CompositeImages* images)
{
   using DoomEternal::BlurImage;
   DoomEternal::TracedCompositeView view;
   if (!ReadConstants(call, 0, &view))
      return;
   const Math::uint2 size = GetSize2D(images->reflections);
   std::array<Image, size_t(BlurImage::Count)> all;
   for (size_t i = 0; i < DoomEternal::BLUR_SOURCES.size(); i++)
   {
      all[i] = FindCompositeImage(call, DoomEternal::BLUR_SOURCES[i].set, DoomEternal::BLUR_SOURCES[i].binding);
      const bool is_occlusion = BlurImage(i) == BlurImage::Occlusion; // FindOcclusion() has looked at it
      if (!is_occlusion && (!all[i] || GetSize2D(all[i]) != size))
         return;
   }
   all[size_t(BlurImage::Depth)].range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   const std::vector<DoomEternal::BlurPass> passes = DoomEternal::MakeBlurPasses(view, rays.smoothness_limit, size, undims);
   for (const DoomEternal::BlurPass& pass : passes)
   {
      Draw::Vulkan::ComputePass dispatch = {.shader = BLUR_SHADERS[size_t(pass.shader)], .inputs = {.constants = std::as_bytes(std::span(&pass.constants, 1))}, .groups = GetGroups(DoomEternal::IsSmall(pass.outputs[0]) ? DoomEternal::GetSmallSize(size) : size)};
      for (size_t i = 0; i < pass.outputs.size(); i++)
      {
         const BlurImage output = pass.outputs[i];
         const auto texture = GetTexture(call.device, BLUR_TEXTURES[size_t(output) - DoomEternal::BLUR_SOURCES.size()], DoomEternal::IsSmall(output) ? DoomEternal::GetSmallSize(size) : size, DoomEternal::GetFormat(output));
         if (!texture)
            return;
         dispatch.outputs[i] = all[size_t(output)] = *texture;
      }
      std::array<Image, size_t(BlurImage::Count)> sources;
      std::ranges::transform(pass.inputs, sources.begin(), [&all](BlurImage input) { return all[size_t(input)]; });
      dispatch.inputs.sources = std::span(sources).first(pass.inputs.size());
      if (!Draw::Vulkan::DispatchCompute(call.command_buffer, dispatch))
         return;
   }
   if (passes.empty())
      return;
   images->reflections = all[size_t(BlurImage::Reflections)];
   images->mask = all[size_t(BlurImage::Mask)];
   images->occlusion = all[size_t(BlurImage::UndimmedOcclusion)];
   rays.blurred++;
   rays.undimmed += undims;
}

// What the composite dims its reflections by
struct CompositeOcclusion
{
   DoomEternal::CompositeInstance instance;
   std::array<Image, size_t(DoomEternal::OcclusionSource::Count)> sources;
};

// Null where it dims nothing, or can't be undone
std::optional<CompositeOcclusion> FindOcclusion(const Call& call)
{
   using DoomEternal::OcclusionSource;
   DoomEternal::CompositeView view;
   CompositeOcclusion found;
   if (!ReadConstants(call, 0, &view) || !ReadConstants(call, 1, &found.instance) || !DoomEternal::HasOcclusion(view))
      return std::nullopt;
   std::array<Math::uint2, size_t(OcclusionSource::Count)> sizes;
   for (size_t i = 0; i < sizes.size(); i++)
   {
      found.sources[i] = FindCompositeImage(call, DoomEternal::OCCLUSION_SOURCES[i].set, DoomEternal::OCCLUSION_SOURCES[i].binding);
      sizes[i] = found.sources[i] ? GetSize2D(found.sources[i]) : Math::uint2();
   }
   if (DoomEternal::CanUndoOcclusion(found.instance, sizes))
      return found;
   static std::atomic<bool> is_logged = false;
   if (!is_logged.exchange(true))
      Log::Warning("DOOM Eternal: ambient occlusion stays on the reflections, their images aren't as expected: {}x{}, scale {} {}", sizes.back().x, sizes.back().y, found.instance.position_to_view_texture.z, found.instance.position_to_view_texture.w);
   return std::nullopt;
}

// The occlusion stays on the environment probes. The images stay the same if anything is missing.
void UndoOcclusion(const Call& call, CompositeOcclusion occlusion, CompositeImages* images)
{
   using DoomEternal::OcclusionSource;
   auto& [instance, sources] = occlusion;
   sources[size_t(OcclusionSource::Mask)] = images->mask;
   sources[size_t(OcclusionSource::Reflections)] = images->reflections;
   constexpr std::array<uint64_t, DoomEternal::OCCLUSION_OUTPUTS.size()> TEXTURES = {"doom_eternal_undimmed_reflections"_h, "doom_eternal_undimmed_mask"_h, "doom_eternal_undimmed_occlusion"_h};
   const Math::uint2 size = GetSize2D(images->reflections);
   Draw::Vulkan::ComputePass pass = {.shader = "DoomEternal_ReflectionsOcclusion"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&instance, 1)), .linear_first = true}, .groups = GetGroups(size)};
   for (size_t i = 0; i < TEXTURES.size(); i++)
   {
      const DoomEternal::OcclusionOutput& output = DoomEternal::OCCLUSION_OUTPUTS[i];
      const auto texture = GetTexture(call.device, TEXTURES[i], size, DoomEternal::GetFormat(output, sources[size_t(output.replaced)].format));
      if (!texture)
         return;
      pass.outputs[i] = *texture;
   }
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, pass))
      return;
   *images = {.reflections = pass.outputs[0], .mask = pass.outputs[1], .occlusion = pass.outputs[2]};
   rays.undimmed++;
}

DrawResult TracedComposite(const Call& call)
{
   last_traced = 0;
   if (!rays.is_full_size)
      return DrawResult::None;
   using DoomEternal::OcclusionSource;
   constexpr auto REFLECTIONS = DoomEternal::OCCLUSION_SOURCES[size_t(OcclusionSource::Reflections)], MASK = DoomEternal::OCCLUSION_SOURCES[size_t(OcclusionSource::Mask)], OCCLUSION = DoomEternal::OCCLUSION_SOURCES[size_t(OcclusionSource::Occlusion)];
   const Image reflections = FindCompositeImage(call, REFLECTIONS.set, REFLECTIONS.binding), mask = FindCompositeImage(call, MASK.set, MASK.binding);
   if (!reflections || !mask)
      return DrawResult::None;
   CompositeImages images = {.reflections = reflections, .mask = mask};
   const std::optional<CompositeOcclusion> occlusion = FindOcclusion(call);
   if (rays.blurs)
      BlurReflections(call, occlusion.has_value(), &images);
   if (occlusion && !images.occlusion)
      UndoOcclusion(call, *occlusion, &images);
   if (images.reflections.image == reflections.image)
      return DrawResult::None;
   const std::array<Draw::Vulkan::BindingOverride, 3> changes = {{
      {.binding = REFLECTIONS.binding, .image = images.reflections, .set = REFLECTIONS.set},
      {.binding = MASK.binding, .image = images.mask, .set = MASK.set},
      {.binding = OCCLUSION.binding, .image = images.occlusion, .set = OCCLUSION.set},
   }};
   return Draw::Vulkan::DrawOriginal(call, std::span(changes).first(images.occlusion ? 3 : 2)) ? DrawResult::Replaced : DrawResult::None;
}

// What an upscaler and frame generation read
struct SceneInputs
{
   TaaImages images;
   DoomEternal::TaaInputs constants;
   Image motion_vectors;
   Image exposure; // Only for an upscaler. Null if it isn't known.
   Math::uint2 render_size;
   Math::uint2 output_size;
   bool has_jitter = false;
   bool for_generation = false; // With the depth's copy that frame generation reads
};

// Without the jitter, and with the motion since the last TAA. Once per TAA that frames are generated from, whatever else it lacks.
std::optional<Camera> UpdateGenerationCamera(const Call& call, const DoomEternal::TaaView& view, std::optional<uint32_t> phase)
{
   auto& game = *call.device_data->game;
   const DoomEternal::KeptView current = {.frame = GetFrame(call), .phase = phase, .view = view};
   DoomEternal::KeptView last;
   {
      const std::scoped_lock lock(game.mutex);
      last = std::exchange(game.last_view, current);
   }
   const bool is_previous = DoomEternal::IsPreviousView(last, current);
   const std::optional<Camera> camera = DoomEternal::FindCamera(view, is_previous ? &last.view : nullptr);
   frame_generation.camera_misses += !camera;
   frame_generation.camera_restarts += camera && !is_previous;
   return camera;
}

// The motion vectors, and the tags of them, the depth and the camera
std::expected<SceneInputs, SrFallback> DrawSceneInputs(const Call& call, const std::optional<TaaImages>& images, bool upscales, bool generates)
{
   auto& game = *call.device_data->game;
   DoomEternal::TaaInputs constants = {};
   DoomEternal::FrameState state = {.has_constants = ReadConstants(call, 0, &constants.view) && ReadConstants(call, 1, &constants.instance)};
   const Math::uint2 output_size = {uint32_t(constants.instance.tex_size.x), uint32_t(constants.instance.tex_size.y)};
   const Math::uint2 size = images ? GetSize2D(images->scene) : output_size;
   if (state.has_constants)
   {
      const Math::uint2 full_size = call.device_data->GetResolutions().output;
      const std::scoped_lock lock(game.mutex);
      // The TAA's targets are the output's in any case
      state.has_expected_size = game.full_size.Pass(output_size == full_size ? size : output_size, DoomEternal::GetBaseSize(full_size, scaling.scale.GetAsked()), bool(scale_limits)) && output_size == full_size;
   }
   const std::optional<uint32_t> phase = DoomEternal::FindJitterPhase(constants.view);
   game.jitter_phase = phase ? int32_t(*phase) : -1;
   const std::optional<DoomEternal::Projection> projection = DoomEternal::FindProjection(constants.view);
   // Of a frame that falls back too: the next one's motion starts from it
   std::optional<Camera> camera = generates && state.has_constants ? UpdateGenerationCamera(call, constants.view, phase) : std::nullopt;
   state.has_jitter = phase || generates; // Frame generation doesn't need it
   state.has_inputs = projection && images && HaveSizes(*images, size, output_size);
   if (const SrFallback fallback = DoomEternal::FindFallback(state); fallback != SrFallback::None)
      return std::unexpected(fallback);
   // Never an upscaler with its own auto exposure
   const Image exposure = upscales ? DrawExposure(call) : Image();
   if (!exposure && !generates)
      return std::unexpected(SrFallback::Exposure);

   constants.render_size = {float(size.x), float(size.y)};
   const auto motion_vectors = GetTexture(call.device, "doom_eternal_motion_vectors"_h, size, VK_FORMAT_R16G16_SFLOAT);
   if (!motion_vectors)
      return std::unexpected(SrFallback::Failed);
   if (motion_vectors->created) // Of another size
   {
      game.upscaler_history.Drop();
      game.generation_history.Drop();
   }
   if (!camera)
      camera = Camera{.vert_fov = projection->vertical_fov, .near_plane = projection->near_plane, .far_plane = projection->far_plane};
   if (phase)
      camera->jitter_pixels = DoomEternal::GetJitter(*phase);
   // For frame generation alone, after a pause too: the upscaler has its own reset
   camera->camera_cut = generates && game.generation_history.IsLost(GetFrame(call));
   call.device_data->SetRenderResolution(size, &*camera);
#if DEVELOPMENT
   ShowDebugView(DrawsMask(call.device));
#endif
   const std::array<Image, 2> sources = {images->depth, images->velocity};
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DoomEternal_SRInputs"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {*motion_vectors}, .groups = GetGroups(size)}))
      return std::unexpected(SrFallback::Failed);
   // Frame generation reads the depth at the present, only from a texture of Luma's
   const auto depth_copy = generates ? GetTexture(call.device, "doom_eternal_depth"_h, size, VK_FORMAT_R32_SFLOAT) : std::nullopt;
   const bool has_copy = depth_copy && Draw::Vulkan::DispatchCompute(call.command_buffer, {.name = "Luma Copy", .shader = "Copy_CS"_h, .inputs = {.sources = {&images->depth, 1}}, .outputs = {*depth_copy}, .groups = GetGroups(size)});
   DB::TagResource(call.command_buffer, DB::Scene::DEPTH, has_copy ? Image(*depth_copy) : images->depth);
   DB::TagResource(call.command_buffer, DB::Scene::MOTION_VECTORS, *motion_vectors);
   return SceneInputs{.images = *images, .constants = constants, .motion_vectors = *motion_vectors, .exposure = exposure, .render_size = size, .output_size = output_size, .has_jitter = phase.has_value(), .for_generation = has_copy};
}

SrFallback DrawSuperResolution(const Call& call, const SceneInputs& scene)
{
   auto& game = *call.device_data->game;
   const VkCommandBuffer commands = call.command_buffer;
   if (!scene.has_jitter)
      return SrFallback::NoJitter;
   if (!scene.exposure)
      return SrFallback::Exposure;
   // The same one in every frame: the game alternates its TAA targets (DLSS Best Practices OUT-4)
   const auto output = GetTexture(call.device, "doom_eternal_output"_h, scene.output_size, VK_FORMAT_R16G16B16A16_SFLOAT);
   if (!output || !DrawMotionBlurInput(call, scene.images, scene.constants))
      return SrFallback::Failed;
   if (output->created)
      game.upscaler_history.Drop(); // Of another size

   const Image mask = DrawsMask(call.device) ? DrawReactiveMask(call, scene.images, scene.constants, scene.exposure, scene.motion_vectors) : Image();
   if (UsesMask(call.device))
   {
      if (!mask)
         return SrFallback::Failed;
      DB::TagResource(commands, DB::Sr::REACTIVE, mask);
   }
   DB::TagResource(commands, DB::Sr::COLOR, scene.images.scene);
   DB::TagResource(commands, DB::Sr::EXPOSURE, scene.exposure);
   DB::TagResource(commands, DB::Sr::OUTPUT, *output);
   const bool reset = game.upscaler_history.IsLost(GetFrame(call));
   if (!SR::Draw(commands, {.output_size = scene.output_size, .render_size = scene.render_size, .reset = reset, .ignores_alpha = true})) // "output_cs" writes 1
      return SrFallback::Failed;
   const Image upscaled = *output;
   if (!Draw::Vulkan::DispatchCompute(commands, {.shader = "DoomEternal_SROutput"_h, .inputs = {.sources = {&upscaled, 1}}, .outputs = {scene.images.target}, .groups = GetGroups(scene.output_size)}))
      return SrFallback::Failed;
   sr_frames.upscaled++;
   sr_frames.resets += reset;
   return SrFallback::None;
}

// Once for each reason
bool IsFirst(std::atomic<uint32_t>* logged, SrFallback reason)
{
   const uint32_t bit = 1u << uint32_t(reason);
   return !(logged->fetch_or(bit) & bit);
}

// Whatever the upscaler misses, the game's TAA draws, and writes all of its targets again. Of a smaller scene, Luma's plain upscale does. Frames are generated
// with either.
DrawResult Taa(const Call& call)
{
   auto& game = *call.device_data->game;
   last_taa = 0;
   scene_has_taa = true;
   call.device_data->MarkPass(PassMarker::Taa);
   const std::optional<TaaImages> images = FindTaaImages(call);
   if (images)
   {
      scaling.rendered = GetSize2D(images->scene);
      CleanScene(call, images->scene); // For the game's TAA too: it divides by 2 + 0.95 * the largest channel, so below -2.1 a color turns white
   }
   const bool upscales = SR::IsActive(), generates = CanGenerate() && !DoomEternal::IsPaused(frame_generation.pause);
   SrFallback fallback = SrFallback::None;
   bool has_inputs = false;
   if (upscales || generates)
   {
      const std::expected<SceneInputs, SrFallback> scene = DrawSceneInputs(call, images, upscales, generates);
      if (!scene)
         fallback = scene.error();
      else if (upscales)
         fallback = DrawSuperResolution(call, *scene);
      has_inputs = scene && scene->for_generation;
      if (has_inputs)
      {
         game.generation_history.End(SrFallback::None, GetFrame(call));
      }
      else if (scene && FG::ShouldGenerate())
      {
         // Core generates from Luma's own images alone: with the game's the frame has none, and the next one that has starts over
         DB::TagResource(call.command_buffer, DB::Scene::DEPTH, scene->images.depth);
         DB::TagResource(call.command_buffer, DB::Scene::MOTION_VECTORS, scene->images.velocity);
      }
      static std::atomic<uint32_t> logged = 0;
      if (generates && !scene && IsFirst(&logged, fallback))
         Log::Warning("DOOM Eternal: no frames are generated because of: {}", DoomEternal::SR_FALLBACK_NAMES[size_t(fallback)]);
   }
   else
   {
      game.jitter_phase = -1;
   }
   frame_generation.has_inputs = has_inputs;
   game.generates = has_inputs;
   game.sr_fallback = fallback;
   if (!upscales) // The engine takes a few frames to go back to its full size
      return images && UpscalePlainly(call, *images) ? DrawResult::Replaced : DrawResult::None;
   game.upscaler_history.End(fallback, GetFrame(call));
   {
      const std::scoped_lock lock(game.mutex);
      game.scale_hold.End(fallback, game.full_size.IsFollowing(), scaling.scale.GetAsked());
   }
   if (fallback == SrFallback::None)
      return DrawResult::Replaced;
   sr_frames.fallback++;
   const bool is_plain = images && UpscalePlainly(call, *images);
   game.is_plain = is_plain;
   static std::atomic<uint32_t> logged = 0;
   if (IsFirst(&logged, fallback))
      Log::Warning("DOOM Eternal: {} draws in place of the upscaler because of: {}", is_plain ? "a plain upscale" : "the game's TAA", DoomEternal::SR_FALLBACK_NAMES[size_t(fallback)]);
   return is_plain ? DrawResult::Replaced : DrawResult::None;
}

DrawResult NoTaa(const Call& call)
{
   last_no_taa = 0;
   scene_has_taa = false;
   const std::optional<TaaImages> images = FindTaaImages(call);
   if (images)
      CleanScene(call, images->scene);
   return images && UpscalePlainly(call, *images) ? DrawResult::Replaced : DrawResult::None;
}

// Not Draw::Vulkan::Copy, which draws: the game may dispatch these from any queue
bool CopyScene(const Call& call, const Image& scene, uint64_t name)
{
   const Math::uint2 size = GetSize2D(scene);
   const auto copy = GetTexture(call.device, name, size, scene.format);
   return copy && Draw::Vulkan::DispatchCompute(call.command_buffer, {.name = "Luma Copy", .shader = "Copy_CS"_h, .inputs = {.sources = {&scene, 1}}, .outputs = {*copy}, .groups = GetGroups(size)});
}

// Glass and heat haze blur the scene between the transparents, with a history of their own. It divides by 4 + relative luminance.
template <uint32_t Scene>
DrawResult RefractionDownsample(const Call& call)
{
   if (const Image scene = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, Scene))
      CleanScene(call, scene);
   return DrawResult::None;
}

// The depth of field's first pass. It blurs the scene in place, between the far and the near transparents: the reactive mask compares both sides of it.
// Its layers are 16 bit in the game too, so it would spread a negative color, whatever draws after it.
DrawResult DepthOfField(const Call& call)
{
   const Image scene = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, DOF_SCENE);
   if (scene)
      CleanScene(call, scene);
   if (!SR::IsActive())
      return DrawResult::None;
   // Without the TAA nothing reads them
   const bool copied = scene && last_taa < RECENT_PRESENTS && DrawsMask(call.device) && CopyScene(call, scene, BEFORE_BLUR);
   auto& game = *call.device_data->game;
   const std::scoped_lock lock(game.mutex);
   game.blur_layers = scene ? std::optional(BlurLayers{.frame = GetFrame(call), .scene = scene.image, .has_before = copied}) : std::nullopt;
   return DrawResult::None;
}

// Its last one, which writes the scene
DrawResult DepthOfFieldComposite(const Call& call)
{
   auto& game = *call.device_data->game;
   const Image scene = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, DOF_TARGET);
   {
      const std::scoped_lock lock(game.mutex);
      if (!scene || !game.blur_layers || !game.blur_layers->has_before || game.blur_layers->scene != scene.image)
         return DrawResult::None;
   }
   if (!Draw::Vulkan::DrawOriginal(call, {}))
      return DrawResult::None;
   const bool copied = CopyScene(call, scene, AFTER_BLUR);
   const std::scoped_lock lock(game.mutex);
   if (game.blur_layers && game.blur_layers->scene == scene.image)
      game.blur_layers->is_complete = copied;
   return DrawResult::Replaced;
}

// ---- Ambient occlusion, in place of the game's directional occlusion ----

int32_t AmbientOcclusion = int32_t(DoomEternal::AmbientOcclusion::Vanilla);
#if DEVELOPMENT
DoomEternal::AoTuning AoScale; // Of the method's own tuning
#else
constexpr DoomEternal::AoTuning AoScale;
#endif

// For the overlay and the dev values
struct
{
   std::atomic<AoFallback> fallback = AoFallback::None;
   std::atomic<bool> has_velocity = false;
   std::atomic<uint32_t> frames = 0;
   std::atomic<uint32_t> fallback_frames = 0; // With the game's own
   std::atomic<uint32_t> restarts = 0; // Of the history
   std::atomic<uint32_t> camera_only_frames = 0; // Without a velocity
} ambient_occlusion;

// The engine's two images, by the parity of its frame's number. In the layout that they have at the occlusion.
struct KeptVelocity
{
   Image image;
   uint64_t frame = 0; // Of the present
};

struct
{
   std::mutex mutex; // Never held while anything is recorded
   std::array<KeptVelocity, 2> kept;
} velocities;

// From the occlusion to the velocity's fill: one function of the engine's (0x1C6F9C0) records both, so on one thread
struct AwaitedFill
{
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   uint64_t frame = 0; // Of the present
   uint32_t parity = 0;
};

thread_local AwaitedFill awaited_fill;

bool ReplacesOcclusion()
{
   return AmbientOcclusion != int32_t(DoomEternal::AmbientOcclusion::Vanilla);
}

Image FindAoImage(const Call& call, const DoomEternal::AoBinding& place)
{
   return DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, place.set, place.binding);
}

// Whether this command buffer has a barrier for the image so far, or a pass that drew to it. True if that isn't known.
bool HasMoved(const Call& call, const Image& image)
{
   const auto [dispatch, recorded] = Tracking::Vulkan::FindCommandBuffer(call.command_buffer);
   return !recorded || !dispatch->objects || !dispatch->objects->restores || std::ranges::contains(recorded->state.layouts, image.image, &Tracking::Vulkan::ImageLayout::image);
}

void SetAoFallback(AoFallback reason)
{
   static std::atomic<uint32_t> logged = 0;
   ambient_occlusion.fallback = reason;
   const uint32_t bit = 1u << uint32_t(reason);
   if (reason != AoFallback::None && !(logged.fetch_or(bit) & bit))
      Log::Warning("DOOM Eternal: Ambient Occlusion falls back because of: {}", DoomEternal::AO_FALLBACK_NAMES[size_t(reason)]);
}

// The occlusion is on another command buffer, which the game may record first and which can't tell the layout that the ids have there. So it reads a copy.
DrawResult KeepGeoIds(const Call& call)
{
   if (!ReplacesOcclusion() || last_occlusion >= RECENT_PRESENTS)
      return DrawResult::None;
   const Image geo_ids = FindAoImage(call, DoomEternal::AO_GEO_IDS);
   if (geo_ids && CopyScene(call, geo_ids, "doom_eternal_ao_geo_ids"_h))
      call.device_data->game->geo_ids_frame = GetFrame(call);
   return DrawResult::None;
}

// The engine moves an image to the layout of its first use on a command buffer before that one runs. If this is the velocity's first, it already had this
// layout at the occlusion, and has it there again when its turn comes.
DrawResult KeepVelocity(const Call& call)
{
   // Not the second one, after the transparents
   if (awaited_fill.command_buffer != call.command_buffer)
      return DrawResult::None;
   const AwaitedFill awaited = std::exchange(awaited_fill, {});
   const uint64_t frame = GetFrame(call);
   if (frame - awaited.frame > 1) // An older occlusion's command buffer, used again
      return DrawResult::None;
   const Image velocity = FindAoImage(call, DoomEternal::AO_FILLED_VELOCITY);
   if (!velocity || HasMoved(call, velocity))
      return DrawResult::None;
   const std::scoped_lock lock(velocities.mutex);
   velocities.kept[awaited.parity] = {.image = velocity, .frame = frame};
   return DrawResult::None;
}

// Doesn't run with the game's setting off
DrawResult Occlusion(const Call& call)
{
   const bool has_run = last_occlusion.exchange(0) < RECENT_PRESENTS;
   // The game has made the images long before
   static std::atomic<bool> is_logged = false;
   if (DoomEternal::allocate_image && DoomEternal::upgraded_ao_images == 0 && Resources::Mirrors::AreUpgradesOn() && !is_logged.exchange(true))
      Log::Warning("DOOM Eternal: the ambient occlusion is in 8 bits, as the game made its images without texture upgrades or under other names");
   auto& game = *call.device_data->game;
   const std::scoped_lock lock(game.occlusion_mutex);
   if (!ReplacesOcclusion())
   {
      game.occlusion.Drop();
      game.occlusion_waits = 0;
      SetAoFallback(AoFallback::None);
      return DrawResult::None;
   }
   const uint64_t frame = GetFrame(call);
   DoomEternal::AoConstants constants;
   static_assert(DoomEternal::AO_CONSTANTS.binding == 0); // ReadConstants'
   const bool has_constants = ReadConstants(call, DoomEternal::AO_CONSTANTS.set, &constants);
   DoomEternal::AoImages images = {.half_depth = FindAoImage(call, DoomEternal::AO_HALF_DEPTH), .output = FindAoImage(call, DoomEternal::AO_OUTPUT)};
   const uint64_t geo_ids_frame = game.geo_ids_frame;
   if (std::max(frame, geo_ids_frame) - std::min(frame, geo_ids_frame) <= DoomEternal::AO_MAX_FRAME_GAP)
      images.geo_ids = FindLumaImage(call.device, "doom_eternal_ao_geo_ids"_h);
   awaited_fill = {};
   constexpr float EXACT_FRAMES = 16777216.f; // From here on a float only has the even ones
   if (has_constants && constants.frame_number.x >= 0.f && constants.frame_number.x < EXACT_FRAMES)
   {
      awaited_fill = {.command_buffer = call.command_buffer, .frame = frame, .parity = uint32_t(constants.frame_number.x) % 2};
      KeptVelocity velocity;
      {
         // This frame's fill keeps it again, for two frames later
         const std::scoped_lock velocity_lock(velocities.mutex);
         velocity = std::exchange(velocities.kept[awaited_fill.parity], {});
      }
      if (velocity.image && frame - velocity.frame <= 2 * DoomEternal::AO_MAX_FRAME_GAP && !HasMoved(call, velocity.image))
         images.velocity = velocity.image;
   }

   // The ids are only copied after a frame with the occlusion, and have the old size in the first one after a resize
   if (images.half_depth && images.geo_ids && DoomEternal::IsHalfSize(GetSize2D(images.half_depth), GetSize2D(images.geo_ids)))
      game.occlusion_waits = 0;
   else
   {
      if (!has_run)
         game.occlusion_waits = 0;
      if (game.occlusion_waits < RECENT_PRESENTS)
      {
         game.occlusion_waits++;
         game.occlusion.Drop();
         ambient_occlusion.fallback_frames++;
         return DrawResult::None;
      }
   }

   const AoFallback fallback = DoomEternal::DrawAmbientOcclusion(call.command_buffer, call.device, has_constants ? &constants : nullptr, images, frame, DoomEternal::AmbientOcclusion(AmbientOcclusion), &game.occlusion, AoScale);
   SetAoFallback(fallback);
   if (fallback != AoFallback::None)
   {
      ambient_occlusion.fallback_frames++;
      return DrawResult::None;
   }
   ambient_occlusion.frames++;
   ambient_occlusion.restarts += game.occlusion.has_restarted;
   ambient_occlusion.has_velocity = game.occlusion.has_velocity;
   if (!game.occlusion.has_velocity && ++ambient_occlusion.camera_only_frames == DoomEternal::AO_RETRY_FRAMES)
      Log::Warning("DOOM Eternal: Ambient Occlusion often has no motion vectors, as their image or its layout isn't known: its history follows the camera alone then");
   return DrawResult::Replaced;
}

DrawResult OcclusionTemporal(const Call& call)
{
   auto& game = *call.device_data->game;
   const std::scoped_lock lock(game.occlusion_mutex);
   if (!game.occlusion.drawn)
      return DrawResult::None;
   if (DoomEternal::DrawTemporalOcclusion(call.command_buffer, call.device, FindAoImage(call, DoomEternal::AO_TEMPORAL_OUTPUT), &game.occlusion))
      return DrawResult::Replaced;
   static std::atomic<bool> is_logged = false;
   if (!is_logged.exchange(true))
      Log::Warning("DOOM Eternal: the game's temporal pass draws over Luma's ambient occlusion, as its output can't be written");
   return DrawResult::None;
}

// For the next frame's TAA. On the CPU alone: this pass runs on the asynchronous queue, whose work Luma's own textures can't share with the graphics one's.
void KeepExposure(const Call& call)
{
   std::array<Math::float4, TONE_MAP_PARMS + 1> constants;
   const Image automatic = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 0, POST_PROCESS_EXPOSURE);
   if (!automatic || !ReadConstants(call, 1, &constants))
      return;
   const std::scoped_lock lock(exposures.mutex);
   exposures.history.Add(GetFrame(call), {.automatic = automatic, .tone_map_parms = constants[TONE_MAP_PARMS]});
}

void OnDestroyImage(VkDevice, VkImage image)
{
   {
      const std::scoped_lock lock(exposures.mutex);
      exposures.history.Remove([image](const SceneExposure& exposure) { return exposure.automatic.image == image; });
   }
   const std::scoped_lock lock(velocities.mutex);
   for (KeptVelocity& velocity : velocities.kept)
   {
      if (velocity.image.image == image)
         velocity = {};
   }
}

DrawResult PostProcess(const Call& call)
{
   last_tonemap = 0;
   KeepExposure(call);
   auto& game = *call.device_data->game;
   {
      const std::scoped_lock lock(game.mutex);
      game.canvas.reset(); // An older frame's
   }
   if (!call.variant_stages.Has(ShaderStage::Compute))
      return DrawResult::None;
   const Image target = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, POST_PROCESS_TARGET);
   if (target.format == VK_FORMAT_R16G16B16A16_SFLOAT)
      return DrawResult::None;
   if (const auto texture = target ? DB::GetTexture(call.device, "doom_eternal_canvas"_h, target.extent.width, target.extent.height, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT) : std::nullopt)
   {
      Image image = *texture;
      Draw::Vulkan::Transition(call.command_buffer, image, VK_IMAGE_LAYOUT_GENERAL);
      const Draw::Vulkan::BindingOverride change = {.binding = POST_PROCESS_TARGET, .image = image, .set = 1};
      const bool drawn = Draw::Vulkan::DrawOriginal(call, {&change, 1});
      Draw::Vulkan::Transition(call.command_buffer, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      if (drawn)
      {
         const std::scoped_lock lock(game.mutex);
         game.canvas = Canvas{.game = target.image, .image = image};
      }
   }
   // The game's image can't hold Luma's: its own shader writes the vanilla picture there, also for a final pass that doesn't find Luma's
   Shaders::Variants::UseOriginal(call.command_buffer, ShaderStage::Compute);
   return DrawResult::None;
}

DrawResult Copy(const Call& call)
{
   const VkImage source = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, COPY_SOURCE).image;
   const VkImage target = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, COPY_TARGET).image;
   auto& game = *call.device_data->game;
   const std::scoped_lock lock(game.mutex);
   if (game.canvas && game.canvas->game == source)
      game.canvas->game = target;
   else if (game.canvas && game.canvas->game == target)
      game.canvas.reset(); // Has another picture now
   return DrawResult::None;
}

// The final pass a second time without the UI, for frame generation: Core brings it to the display as the game's image. And how much of each pixel is the UI's,
// for DLSS-G, which doesn't interpolate the UI then.
void DrawHudless(const Call& call, const Image& canvas)
{
   constexpr uint32_t FINAL_UI = 4, FINAL_TARGET = 5; // In set 1
   constexpr size_t UPSAMPLE_TARGET_OFFSET = 7;

   struct
   {
      std::array<Math::float4, 10> view;
      std::array<Math::float4, 10> instance;
   } constants;

   const Image target = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, FINAL_TARGET);
   if (!canvas || !target || !ReadConstants(call, 0, &constants.view) || !ReadConstants(call, 1, &constants.instance))
      return;
   if (const Math::float4& offset = constants.instance[UPSAMPLE_TARGET_OFFSET]; offset.x != 0.f || offset.y != 0.f) // Only a part of the image
      return;
   const Math::uint2 size = GetSize2D(target);
   // In the target's format, whose steps the dither is for
   const auto hudless = GetTexture(call.device, DB::Fg::HUDLESS, size, target.format);
   if (!hudless || !Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DoomEternal_Hudless"_h, .inputs = {.sources = {&canvas, 1}, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {*hudless}, .groups = GetGroups(size)}))
      return;
   DB::TagResource(call.command_buffer, DB::Fg::HUDLESS);
   frame_generation.hudless_frames++;

   if (FG::GetRuntimeInfo().active_provider != FG::Type::DlssG) // The others don't read it
      return;
   const Image ui = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, FINAL_UI);
   const auto alpha = ui ? GetTexture(call.device, DB::Fg::UI_ALPHA, size, VK_FORMAT_R8_UNORM) : std::nullopt;
   if (!alpha || !Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DoomEternal_UiAlpha"_h, .inputs = {.sources = {&ui, 1}, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {*alpha}, .groups = GetGroups(size)}))
      return;
   DB::TagResource(call.command_buffer, DB::Fg::UI_ALPHA);
   frame_generation.ui_alpha_frames++;
}

DrawResult Final(const Call& call)
{
   const Image bound = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, FINAL_CANVAS);
   auto& game = *call.device_data->game;
   Image image; // Luma's canvas. Null: the game's is read.
   {
      const std::scoped_lock lock(game.mutex);
      // Not one of an older frame: a frame without a post process shows what the game has in its image. The present may have come since the post process.
      if (game.canvas && game.canvas->game == bound.image && last_tonemap <= 1 && (!game.canvas->reader || game.canvas->reader == call.command_buffer))
      {
         game.canvas->reader = call.command_buffer;
         image = game.canvas->image;
      }
   }
   // Once per frame, as a screenshot runs the pass twice. Not of a fullscreen video, which has no TAA.
   if (game.generates.exchange(false) && Resources::LumaCBuffers::cb_luma_global_settings.GameSettings.IsVideo == 0.f)
      DrawHudless(call, image ? image : bound);
   if (!image)
      return DrawResult::None;
   const Draw::Vulkan::BindingOverride change = {.binding = FINAL_CANVAS, .image = image, .set = 1};
   return Draw::Vulkan::DrawOriginal(call, {&change, 1}) ? DrawResult::Replaced : DrawResult::None;
}

// The engine asks for a video's frame before it draws it, maybe on another thread
struct
{
   DoomEternal::VideoRanges ranges;
   CRITICAL_SECTION* engine_lock = nullptr;
   safetyhook::InlineHook get_frame;
} videos;

void* OnVideoFrame(std::byte* video, std::byte* frame)
{
   // Not call(): it would hold the hook's own mutex while the engine waits for its lock. The hook stays for good.
   return videos.ranges.OnFrame(*videos.engine_lock, [](std::byte* of, std::byte* to) { return videos.get_frame.unsafe_call<void*>(of, to); }, video, frame);
}

// Luma's shaders decode full range, unless this draw's constants say otherwise
DrawResult DecodeVideo(const Call& call)
{
   constexpr uint32_t SURFACE_SET = 2, SURFACE_CONSTANTS = 0, LUMA_PLANE = 1;
   const VkImage plane = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Pixel, SURFACE_SET, LUMA_PLANE).image;
   if (!videos.ranges.IsLimited(reinterpret_cast<uint64_t>(plane)) || !call.variant_stages.Has(ShaderStage::Pixel))
      return DrawResult::None;
   DoomEternal::SurfaceConstants constants;
   if (DB::Vulkan::ReadBoundCBuffer(call.command_buffer, ShaderStage::Pixel, SURFACE_SET, SURFACE_CONSTANTS, std::as_writable_bytes(std::span(constants))))
   {
      DoomEternal::MarkLimited(constants);
      const Draw::Vulkan::BindingOverride change = {.binding = SURFACE_CONSTANTS, .constants = std::as_bytes(std::span(constants)), .set = SURFACE_SET};
      if (Draw::Vulkan::DrawOriginal(call, {&change, 1}))
         return DrawResult::Replaced;
   }
   // Lasts until the game binds a pipeline: a full range video drawn before that would get it too
   Shaders::Variants::UseOriginal(call.command_buffer, ShaderStage::Pixel);
   return DrawResult::None;
}

DrawResult Video(const Call& call)
{
   last_video = 0;
   return DecodeVideo(call);
}

void InstallVideos()
{
   if (const std::optional<DoomEternal::VideoFunction> found = DoomEternal::FindGetVideoFrame())
   {
      if (auto hook = safetyhook::InlineHook::create(found->get_frame, &OnVideoFrame, safetyhook::InlineHook::StartDisabled))
      {
         videos.engine_lock = found->lock;
         videos.get_frame = std::move(*hook);
         if (videos.get_frame.enable())
            return;
      }
   }
   Log::Warning("DOOM Eternal: the videos' range isn't known, all of them are shown in full range");
}

safetyhook::InlineHook ngx_start;

// The game starts NGX when it creates its device, before Luma does, and all of the process gets the DLSS that the first start finds. With Luma's folder
// first that is Luma's, for the game's own DLSS option too, instead of the 2.3 next to the executable. Streamline's DLSS-G is only found in these folders too.
int32_t OnStartNgx(uint64_t application, const wchar_t* data_path, void* instance, void* physical_device, void* device, const void* info, int32_t version)
{
   if (!info)
   {
      const std::wstring luma = System::Paths::GetRuntimeDirectory(L"DLSS", L"nvngx_dlss.dll").wstring();
      const std::wstring streamline = System::Paths::GetRuntimeDirectory(L"Streamline", L"sl.interposer.dll", L"Streamline").wstring();
      const std::wstring game = System::Modules::GetPath(nullptr).parent_path().wstring();
      const wchar_t* const paths[] = {luma.c_str(), streamline.c_str(), game.c_str()};
      const NVSDK_NGX_FeatureCommonInfo with_paths = {.PathListInfo = {const_cast<const wchar_t**>(paths), uint32_t(std::size(paths))}};
      const int32_t result = ngx_start.unsafe_call<int32_t>(application, data_path, instance, physical_device, device, &with_paths, version);
      if (result == NVSDK_NGX_Result_Success)
         return result;
      Log::Warning("DOOM Eternal: NGX doesn't start with Luma's folders (0x{:08X}), so it starts as the game has it", uint32_t(result));
   }
   return ngx_start.unsafe_call<int32_t>(application, data_path, instance, physical_device, device, info, version);
}

template <typename Function>
bool InstallHook(Function target, Function detour, safetyhook::InlineHook* hook)
{
   if (!target)
      return false;
   auto created = safetyhook::InlineHook::create(target, detour, safetyhook::InlineHook::StartDisabled);
   if (!created)
      return false;
   *hook = std::move(*created);
   if (hook->enable())
      return true;
   *hook = {};
   return false;
}

bool InstallRenderScale()
{
   const std::optional<DoomEternal::RenderScaleCode> code = scale_limits ? DoomEternal::FindRenderScaleCode() : std::nullopt;
   if (!code)
      return false;
   scaling.scale.Use(*code);
   scaling.refresh = code->refresh;
   if (InstallHook<DoomEternal::GetBaseRatio>(code->get_ratio, &OnGetBaseRatio, &scaling.get_ratio) && InstallHook<DoomEternal::WriteBaseSize>(code->change_mode, &OnChangeMode, &scaling.change_mode) &&
      InstallHook<DoomEternal::WriteBaseSize>(code->update, &OnUpdateBaseSize, &scaling.update))
      return true;
   for (safetyhook::InlineHook* const hook : {&scaling.get_ratio, &scaling.change_mode, &scaling.update})
      *hook = {};
   return false;
}

bool InstallLodBias()
{
   const std::optional<DoomEternal::LodBiasCode> code = DoomEternal::FindLodBiasCode();
   if (!code)
      return false;
   scaling.lod_bias = code->variable;
   return InstallHook<DoomEternal::UpdateSamplers>(code->update, &OnUpdateSamplers, &scaling.update_samplers);
}

// All of them or none
bool InstallBloomSize()
{
   const std::optional<DoomEternal::BloomCode> code = DoomEternal::FindBloomCode();
   if (!code)
      return false;
   scaling.bloom.Use(*code);
   if (InstallHook<DoomEternal::ResizeTarget>(code->resize_target, &OnResizeTarget, &scaling.resize_target) && InstallHook<DoomEternal::CompareTarget>(code->compare_target, &OnCompareTarget, &scaling.compare_target) &&
      InstallHook<DoomEternal::CompareImages>(code->compare_images, &OnCompareImages, &scaling.compare_images))
      return true;
   for (safetyhook::InlineHook* const hook : {&scaling.resize_target, &scaling.compare_target, &scaling.compare_images})
      *hook = {};
   return false;
}

void InstallUpscalerHooks()
{
   if (!InstallHook<DoomEternal::SetScaleLimits>(DoomEternal::FindFunction<DoomEternal::SetScaleLimits>(DoomEternal::Patterns::SET_SCALE_LIMITS), &OnSetScaleLimits, &scale_limits))
      Log::Warning("DOOM Eternal: the resolution scaling can't be held at 100%, the upscalers need it off");
   scaling.is_available = InstallRenderScale();
   if (!scaling.is_available)
      Log::Warning("DOOM Eternal: Render Scale stays at 100%, the engine's code isn't the known one or can't be hooked");
   if (scaling.is_available && !InstallLodBias())
      Log::Warning("DOOM Eternal: the textures' mip bias doesn't follow Render Scale, the engine's code isn't the known one or can't be hooked");
   if (scaling.is_available && !InstallBloomSize())
      Log::Warning("DOOM Eternal: bloom and lens flares have the rendered size, the engine's code isn't the known one or can't be hooked");
   if (!InstallHook<DoomEternal::StartNgx>(DoomEternal::FindFunction<DoomEternal::StartNgx>(DoomEternal::Patterns::START_NGX), &OnStartNgx, &ngx_start))
      Log::Warning("DOOM Eternal: the game's NGX start isn't known, DLSS runs on the game's own nvngx_dlss.dll");
   rays.variables = DoomEternal::FindRayVariables();
   if (!rays.variables)
      Log::Warning("DOOM Eternal: the ray traced reflections stay the game's, the engine's code isn't the known one");
}

// Not in the sandbox
void OnInitDevice(DeviceData& device_data)
{
   // The engine makes its first device on its main thread, before its render thread and the first swapchain
   static std::once_flag installed;
   std::call_once(installed, [] {
      frame_generation.pause = DoomEternal::FindPause();
      if (!frame_generation.pause.map)
         Log::Warning("DOOM Eternal: the game's pause wasn't found in this build, frames are generated in the pause menu too");
      std::byte* const frame_start = DoomEternal::FindFrameStart();
      if (!frame_start || !DoomEternal::InstallFrameStart(frame_start, OnFrameStart))
         Log::Warning("DOOM Eternal: the start of the game's frame wasn't found in this build, Low Latency and the frame rate limits wait after the input is read");
   });
   // Only with it on by now, and not where no provider can run: the game keeps its asynchronous post process then. Later it can be turned off and on again until
   // the game restarts.
   if (frame_generation.can_run || !FG::Vulkan::HasProvider(std::get<VkDevice>(device_data.device)))
      return;
   // Before the hook, which changes the code that the search knows
   frame_generation.queue = DoomEternal::FindPostProcessQueueCode();
   if (frame_generation.queue) // Before the hook too, from when on only that one does it
      DoomEternal::HoldPostProcessQueue(*frame_generation.queue, true, &frame_generation.async_post_process);
   frame_generation.can_run = true;
   if (!frame_generation.queue || !InstallHook<DoomEternal::ChoosePostProcessQueue>(frame_generation.queue->choose_queue, &OnChoosePostProcessQueue, &frame_generation.choose_queue))
      Log::Warning("DOOM Eternal: the game's asynchronous post process can't be turned off, frame generation may not run");
}

// A fullscreen video is drawn into the UI's target and nothing is tonemapped. The final pass can't tell it from the UI by itself.
void OnPresent(DeviceData& device_data, IDXGISwapChain*)
{
   UpdateRenderScale(device_data);
   UpdateRays();
   // One frame late for what was written since, but for a game that can't be hooked all there is
   if (frame_generation.can_run && frame_generation.queue && !frame_generation.choose_queue)
      DoomEternal::HoldPostProcessQueue(*frame_generation.queue, true, &frame_generation.async_post_process);
   // No TAA tells the scene's size then
   if ((!SR::IsActive() && !frame_generation.has_inputs) || last_taa >= RECENT_PRESENTS)
      device_data.SetRenderResolution(device_data.GetResolutions().output);
   Resources::LumaCBuffers::cb_luma_global_settings.GameSettings.IsVideo = last_video < RECENT_PRESENTS && last_tonemap >= RECENT_PRESENTS ? 1.f : 0.f;
   for (std::atomic<uint32_t>* const last : {&last_tonemap, &last_video, &last_taa, &last_no_taa, &last_traced, &last_occlusion})
   {
      if (*last < UINT32_MAX / 2)
         ++*last;
   }
#if DEVELOPMENT
   if (!Trace::DebugDraw::ShowMvView(MvDebugView))
      Settings::Set("mv_debug_view", Trace::DebugDraw::MV_VIEW_OFF);
#endif
}

void DrawSettings(DeviceData& device_data)
{
   const auto warn = [](std::string_view text) { UI::Widgets::Banner(UI::Widgets::Tone::Warning, text); };
   if (ReplacesOcclusion() && last_tonemap < RECENT_PRESENTS && last_occlusion >= RECENT_PRESENTS)
      warn("XeGTAO and GT-VBAO need Directional Occlusion enabled in the video settings.");
   const SrFallback fallback = device_data.game->sr_fallback;
   if (FG::ShouldGenerate() && last_tonemap < RECENT_PRESENTS)
   {
      if (last_taa >= RECENT_PRESENTS && last_no_taa < RECENT_PRESENTS)
         warn("Frame Generation needs the game's temporal anti-aliasing, which isn't running. In the game's video settings, turn anti-aliasing on and, on an NVIDIA GPU, the game's own DLSS off.");
      else if (last_taa < RECENT_PRESENTS && fallback == SrFallback::Scaled && !SR::IsActive())
         warn("Frame Generation needs resolution scaling turned off in the game's video settings.");
      if (frame_generation.can_run && GetAsyncPostProcess() != 0)
         warn("Frame Generation may not work with this version of the game.");
   }
   if (!SR::IsActive() || last_tonemap >= RECENT_PRESENTS)
      return;
   if (RenderScale < 1.f && !scaling.is_available)
      warn("Render Scale doesn't work with this version of the game and stays at 100%.");
   if (const SrFallback reason = device_data.game->hold_reason; reason != SrFallback::None)
      warn(std::format("Render Scale is held at 100%, because the upscaler kept failing below it. Reason: {}. Luma tries it again once the upscaler has worked at 100% for a while, or at once if you change Render Scale or the upscaler.", DoomEternal::SR_FALLBACK_NAMES[size_t(reason)]));
   if (last_taa >= RECENT_PRESENTS && last_no_taa < RECENT_PRESENTS)
      warn("The upscaler replaces the game's temporal anti-aliasing, which isn't running. In the game's video settings, turn anti-aliasing on and, on an NVIDIA GPU, the game's own DLSS off.");
   else if (last_taa < RECENT_PRESENTS && fallback != SrFallback::None && device_data.game->is_plain)
      warn(std::format("The scene is upscaled without the upscaler. Reason: {}.", DoomEternal::SR_FALLBACK_NAMES[size_t(fallback)]));
   else if (last_taa < RECENT_PRESENTS && fallback == SrFallback::Scaled && scaling.scale.GetAsked() >= 1.f)
      warn("The game's TAA is drawing in place of the upscaler, because the game's resolution scaling is changing the size of the scene. Turn resolution scaling off in the game's video settings.");
   else if (last_taa < RECENT_PRESENTS && fallback != SrFallback::None)
      warn(std::format("The game's TAA is drawing in place of the upscaler. Reason: {}.", DoomEternal::SR_FALLBACK_NAMES[size_t(fallback)]));
}

#if DEVELOPMENT
void DrawDevelopment(DeviceData& device_data)
{
   const auto& game = *device_data.game;
   const Camera camera = device_data.GetFrameInfo().camera;
   constexpr float DEGREES = 57.29578f;
   UI::Widgets::Property("Super Resolution", std::format("{} frames, {} resets, {} without the upscaler, now because of: {}", sr_frames.upscaled.load(), sr_frames.resets.load(), sr_frames.fallback.load(), DoomEternal::SR_FALLBACK_NAMES[size_t(game.sr_fallback.load())]));
   const Math::uint2 rendered = scaling.rendered, output = device_data.GetResolutions().output;
   UI::Widgets::Property("Render Scale", std::format("{}x{} to {}x{}, asked for {:.0f}%, the engine has {:.1f}%, {} frames upscaled plainly{}", rendered.x, rendered.y, output.x, output.y, scaling.scale.GetAsked() * 100.f, 100.f / scaling.scale.GetRatio().value_or(1.f), sr_frames.plain.load(), scaling.is_available ? "" : ", not available"));
   UI::Widgets::Property("Camera", std::format("phase {}, jitter {:.4f} {:.4f} px, vertical FOV {:.1f}, near {:.4f} m, far {:.0f} m", game.jitter_phase.load(), camera.jitter_pixels.x, camera.jitter_pixels.y, camera.vert_fov * DEGREES, camera.near_plane, camera.far_plane));
   UI::Widgets::Property("Frame Generation", std::format("{}, {} frames without the UI, {} without the camera's matrices, {} without its motion, asynchronous post process {}{}", frame_generation.has_inputs ? "inputs" : "no inputs", frame_generation.hudless_frames.load(), frame_generation.camera_misses.load(), frame_generation.camera_restarts.load(), GetAsyncPostProcess(), DoomEternal::IsPaused(frame_generation.pause) ? ", paused" : ""));
   UI::Widgets::Property("Ray Traced Reflections", std::format("{}, changes 0b{:04b}, {}{}", rays.is_full_size ? "full size" : "the game's size", rays.changes.load(), rays.is_patched ? "patched" : "not patched", rays.variables ? "" : ", the engine's variables aren't known"));
   UI::Widgets::Property("Reactive Mask", std::format("{} frames with a depth of field, {} recorded before it", sr_frames.blurred.load(), sr_frames.late_blurs.load()));
   UI::Widgets::Property("Ambient Occlusion", std::format("{} frames, {} of the game's, {} restarts, {}, {} images upgraded, fallback: {}", ambient_occlusion.frames.load(), ambient_occlusion.fallback_frames.load(), ambient_occlusion.restarts.load(), ambient_occlusion.has_velocity ? "velocity" : "no velocity", DoomEternal::upgraded_ao_images.load(), DoomEternal::AO_FALLBACK_NAMES[size_t(ambient_occlusion.fallback.load())]));
}

void RegisterDevValues()
{
   Trace::RegisterCounter("sr.upscaled_frames", &sr_frames.upscaled);
   Trace::RegisterCounter("sr.fallback_frames", &sr_frames.fallback);
   Trace::RegisterCounter("sr.plain_frames", &sr_frames.plain);
   Trace::RegisterCounter("sr.resets", &sr_frames.resets);
   Trace::RegisterCounter("sr.blurred_frames", &sr_frames.blurred);
   Trace::RegisterCounter("sr.late_blurs", &sr_frames.late_blurs);
   Trace::RegisterValue("fg.has_inputs", [] { return double(last_taa < RECENT_PRESENTS && frame_generation.has_inputs); });
   Trace::RegisterCounter("fg.hudless_frames", &frame_generation.hudless_frames);
   Trace::RegisterCounter("fg.ui_alpha_frames", &frame_generation.ui_alpha_frames);
   Trace::RegisterCounter("fg.camera_misses", &frame_generation.camera_misses);
   Trace::RegisterCounter("fg.camera_restarts", &frame_generation.camera_restarts);
   Trace::RegisterCounter("fg.frame_starts", &frame_generation.frame_starts);
   Trace::RegisterValue("fg.async_post_process", [] { return double(GetAsyncPostProcess()); });
   Trace::RegisterValue("fg.paused", [] { return double(DoomEternal::IsPaused(frame_generation.pause)); }); // The game's, with frame generation off too
   // What that is made of, as without a map if it can't be read
   Trace::RegisterValue("fg.pause_state", [] { return double(DoomEternal::ReadPauseParts(frame_generation.pause).value_or(DoomEternal::PauseParts{}).state); });
   Trace::RegisterValue("fg.pause_is_server", [] { return double(DoomEternal::ReadPauseParts(frame_generation.pause).value_or(DoomEternal::PauseParts{}).is_server); });
   Trace::RegisterValue("fg.pause_time", [] { return double(DoomEternal::ReadPauseParts(frame_generation.pause).value_or(DoomEternal::PauseParts{}).paused_time); });
   Trace::RegisterValue("rt.traced", [] { return double(last_traced < RECENT_PRESENTS); });
   Trace::RegisterValue("rt.full_size", [] { return double(rays.is_full_size.load()); });
   Trace::RegisterValue("rt.changes", [] { return double(rays.changes.load()); }); // RayChange
   Trace::RegisterValue("rt.min_smoothness", [] { return double(rays.smoothness_limit.load()); });
   Trace::RegisterCounter("rt.blurred", &rays.blurred);
   Trace::RegisterCounter("rt.undimmed", &rays.undimmed);
   Trace::RegisterCounter("ao.frames", &ambient_occlusion.frames);
   Trace::RegisterCounter("ao.fallback_frames", &ambient_occlusion.fallback_frames);
   Trace::RegisterCounter("ao.restarts", &ambient_occlusion.restarts);
   Trace::RegisterCounter("ao.camera_only_frames", &ambient_occlusion.camera_only_frames);
   Trace::RegisterCounter("ao.upgraded_images", &DoomEternal::upgraded_ao_images);
   Trace::RegisterValue("ao.fallback", [] { return double(ambient_occlusion.fallback.load()); }); // AoFallback
   Trace::RegisterValue("ao.has_velocity", [] { return double(ambient_occlusion.has_velocity.load()); });
   Trace::RegisterValue("sr.game_taa", [] { return double(last_taa < RECENT_PRESENTS); });
   Trace::RegisterValue("sr.no_game_taa", [] { return double(last_no_taa < RECENT_PRESENTS); }); // Its own DLSS, or none
   Trace::RegisterValue("sr.render_scale", [] { return 1.0 / double(scaling.scale.GetRatio().value_or(1.f)); }); // What the engine has
   Trace::RegisterValue("sr.render_width", [] { return double(scaling.rendered.load().x); }); // Of the last scene
   Trace::RegisterValue("sr.render_height", [] { return double(scaling.rendered.load().y); });
   Trace::RegisterValue("sr.bloom_size", [] { return double(scaling.bloom.GetWidth()); }); // Of its largest image, 0 if it's the engine's own size
   Trace::RegisterCounter("sr.bloom_resizes", &scaling.bloom_resizes);
   Trace::RegisterValue("sr.lod_bias_offset", [] { return double(scaling.lod_bias_offset); }); // On top of the player's r_dlssTextureLodBias
}
#endif

using Resources::LumaCBuffers::cb_luma_global_settings;
using Settings::Range;
using Settings::Setting;
using Settings::Sources::Binding;

// For what lasts a session
Settings::Value KeepDefault(const Setting& setting, const Settings::Value&)
{
   return setting.default_value;
}

std::string FormatPercent(const Settings::Value& value)
{
   return std::format("{:.0f}%", std::get<float>(value) * 100.f);
}

// Not in the sandbox. Before the others, so it's the first one of its category.
const Setting RENDER_SCALE_SETTINGS[] = {
   {
      .key = "RenderScale",
      .label = "Render Scale (%)",
      .tooltip = "The resolution the game renders at, upscaled by DLSS/FSR/XeSS or Luma TAA. Replaces the game's resolution scaling while they run.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 1.f,
      .range = Range{DoomEternal::MIN_RENDER_SCALE, 1.f},
      .format = FormatPercent,
      .source = Binding{&RenderScale},
   },
};

const Setting SETTINGS[] = {
   {
      .key = "RCASSharpness",
      .label = "RCAS Sharpness",
      .tooltip = "Sharpening applied after any anti-aliasing (0 = off). Replaces the Sharpening video setting while HDR Tonemap is on, does nothing while it's off.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.RCASSharpness},
      .live = true,
   },
#if DEVELOPMENT
   {
      .key = "ReactiveMask",
      .label = "Reactive Mask",
      .tooltip = "FSR's, XeSS's and Luma TAA's reactive mask, from the scene with and without its transparents. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&ReactiveMask},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveScale",
      .label = "Reactive Scale",
      .tooltip = "The transparents' reactivity, scaled. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = REACTIVE_SCALE,
      .range = Range{0.f, 4.f},
      .format = "%.2f",
      .source = Binding{&ReactiveScale},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveThreshold",
      .label = "Reactive Threshold",
      .tooltip = "Scaled reactivity under it is 0, from it on 0.9 (AMD's binary mask and default).\n0: the scaled reactivity itself. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = REACTIVE_THRESHOLD,
      .range = Range{0.f, 1.f},
      .format = "%.2f",
      .source = Binding{&ReactiveThreshold},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveChange",
      .label = "Reactive Change",
      .tooltip = "Only transparents whose reactivity changed by this much since the previous frame are in the mask.\n0: all of them, static glass and lamps too. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = REACTIVE_CHANGE,
      .range = Range{0.f, 1.f},
      .format = "%.2f",
      .source = Binding{&ReactiveChange},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "mv_debug_view",
      .label = "MV Debug View",
      .tooltip = "Shows the motion vectors (absolute, in pixels) or a mask's red channel through Core's debug draw.\n"
                 "The game's image in frames without them. The Trace tab has the debug draw's options. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = Trace::DebugDraw::MV_VIEW_OFF,
      .enum_labels = MV_VIEW_LABELS,
      .source = Binding{&MvDebugView},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "WaitAtFrameStart",
      .label = "Wait at the Frame's Start",
      .tooltip = "Low Latency and the frame rate limits wait before the game reads its input. Off: after the present, to compare. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&WaitAtFrameStart},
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
      .key = "Blowout",
      .label = "Blowout",
      .tooltip = "How much bright colors fade to white, HDR only (1 = vanilla, 0 = keep their color).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Blowout},
      .live = true,
   },
   {
      .key = "ColorGradingIntensity",
      .label = "Color Grading Intensity",
      .tooltip = "Strength of the color grading (1 = vanilla, 0 = neutral).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.ColorGradingIntensity},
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
};

constexpr std::array<std::string_view, size_t(DoomEternal::AmbientOcclusion::Count)> AMBIENT_OCCLUSION_LABELS = {"Vanilla", "XeGTAO", "GT-VBAO"};

// Not in the sandbox
const Setting OCCLUSION_SETTINGS[] = {
   {
      .key = "AmbientOcclusion",
      .label = "Ambient Occlusion",
      .tooltip = "Replaces Directional Occlusion with XeGTAO or GT-VBAO (cleaner; GT-VBAO has less dark halo around thin objects). Requires Directional Occlusion enabled in the video settings.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = int32_t(DoomEternal::AmbientOcclusion::Vanilla),
      .enum_labels = AMBIENT_OCCLUSION_LABELS,
      .source = Binding{&AmbientOcclusion},
      .live = true,
   },
#if DEVELOPMENT
   {
      .key = "AORadius",
      .label = "Radius",
      .tooltip = "The chosen method's own radius, scaled. Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.1f, 4.f},
      .format = "%.2f",
      .source = Binding{&AoScale.radius},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "AOGunRadius",
      .label = "Gun Radius",
      .tooltip = "The same on the first person gun. Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.1f, 4.f},
      .format = "%.2f",
      .source = Binding{&AoScale.gun_radius},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "AOPower",
      .label = "Power",
      .tooltip = "The chosen method's own power, scaled: higher is darker. Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.1f, 4.f},
      .format = "%.2f",
      .source = Binding{&AoScale.power},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "GTVBAOThickness",
      .label = "GT-VBAO Thickness",
      .tooltip = "How far GT-VBAO takes what it sees to go on behind it, scaled. Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.1f, 4.f},
      .format = "%.2f",
      .source = Binding{&AoScale.thickness},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
};

const Setting EFFECT_SETTINGS[] = {
   {
      .key = "VignetteIntensity",
      .label = "Vignette Intensity",
      .tooltip = "Scales the vignette darkening (1 = vanilla, 0 = none).",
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
      .source = Binding{&cb_luma_global_settings.GameSettings.HideGameplayUI},
      .live = true,
      .save_value = KeepDefault,
   },
};

// Not in the sandbox
const Setting RAY_SETTINGS[] = {
   {
      .key = "FullSizeReflections",
      .label = "Enhanced Ray Traced Reflections",
      .tooltip = "Traces reflections for every pixel, without screen space reflections, and ambient occlusion no longer darkens them. Sharper and steadier, but slower. Hair, blood splashes and screens may be missing in reflections. Requires Ray Tracing enabled in the video settings.",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = false,
      .source = Binding{&FullSizeReflections},
      .live = true,
   },
   {
      .key = "RoughReflections",
      .label = "Reflections on Rough Surfaces",
      .tooltip = "Adds ray traced reflections to rougher surfaces and blurs them by the roughness and the distance of what they reflect, instead of sharp ones as in the original game. Slower.",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = false,
      .source = Binding{&RoughReflections},
      .live = true,
   },
#if DEVELOPMENT
   {
      .key = "RTRayJitter",
      .label = "RT Ray Jitter",
      .tooltip = "Full resolution reflections start where the frame's jitter samples the surface. Off: the game's own, with the wrong sign horizontally. Not saved.",
      .category = "Effects",
      .game_table = "Effects",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RTRayJitter},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTRayOffset",
      .label = "RT Ray Offset",
      .tooltip = "Full resolution reflections start closer to the surface. Off: the game's own distance, 1.7 cm per meter. Not saved.",
      .category = "Effects",
      .game_table = "Effects",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RTRayOffset},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
};

std::optional<std::string> FullSizeReflectionsDisabled()
{
   return rays.variables ? std::optional<std::string>() : "Not available with this version of the game.";
}

std::optional<std::string> RoughReflectionsDisabled()
{
   // The shader is only known once the game has made it
   if (last_traced < RECENT_PRESENTS && !rays.is_patched)
      return "Not available with this version of the game.";
   if (const std::optional<std::string> reason = FullSizeReflectionsDisabled())
      return reason;
   return FullSizeReflections != 0 ? std::optional<std::string>() : "Enable Enhanced Ray Traced Reflections first.";
}

const Settings::Compatibility::Rule RAY_RULES[] = {
   {.id = "doom_eternal_full_size_reflections", .setting = "FullSizeReflections", .check = FullSizeReflectionsDisabled},
   {.id = "doom_eternal_rough_reflections", .setting = "RoughReflections", .check = RoughReflectionsDisabled},
};

std::optional<std::string> VideoBoostDisabled()
{
   return Settings::Get<bool>("VideoAutoHDREnable") ? std::optional<std::string>() : "Enable Video AutoHDR first.";
}

std::optional<std::string> RenderScaleDisabled()
{
   if (!scaling.is_available)
      return "Not available with this version of the game.";
   return SR::IsActive() ? std::optional<std::string>() : "Enable Super Resolution first.";
}

const Settings::Compatibility::Rule RENDER_SCALE_RULES[] = {
   {.id = "doom_eternal_render_scale", .setting = "RenderScale", .check = RenderScaleDisabled},
};

const Settings::Compatibility::Rule RULES[] = {
   {.id = "doom_eternal_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
};
} // namespace

void Luma::Game::Init()
{
   // Its shaders are debug builds with other hashes: no TAA is known there, so no upscaler is offered
   const bool is_sandbox = System::Modules::GetPath(nullptr).filename().wstring().starts_with(L"DOOMSandBox");
   SetInfo(Info{
      .version = "1.0.0",
      .description = DESCRIPTION,
      .credits = CREDITS,
      .links = LINKS,
      .state = DevelopmentState::WorkInProgress,
   });

   if (!is_sandbox)
   {
      Settings::Register(RENDER_SCALE_SETTINGS);
      Settings::Compatibility::Register(RENDER_SCALE_RULES);
   }
   Settings::Register(SETTINGS);
   if (!is_sandbox)
      Settings::Register(OCCLUSION_SETTINGS);
   Settings::Register(EFFECT_SETTINGS);
   Settings::Compatibility::Register(RULES);
   if (!is_sandbox)
   {
      Settings::Register(RAY_SETTINGS);
      Settings::Compatibility::Register(RAY_RULES);
   }
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);
   // The scene, its history, what's behind the water and glass, reflections, bloom, the particles' light and the post process' target. Core's patch of the
   // shaders that write them as storage images keeps the format's range. The 3D ones (light scattering, sky) stay the game's.
   Resources::Upgrade::Rules rules = {.formats = {DXGI_FORMAT_R11G11B10_FLOAT}, .misdeclared_storage_shaders = {std::begin(COPY_CS), std::end(COPY_CS)}, .size_filters = Resources::Upgrade::SizeFilters::All};
   if (!is_sandbox && InstallHook<DoomEternal::AllocateImage>(DoomEternal::FindAllocateImage(), &DoomEternal::OnAllocateImage, &DoomEternal::allocate_image))
   {
      // Never without the filter, which leaves out all of this format but the ambient occlusion
      rules.formats.push_back(DXGI_FORMAT_R8G8B8A8_UNORM);
      rules.filter_upgrade_resource = DoomEternal::FilterUpgrade;
   }
   else if (!is_sandbox)
      Log::Warning("DOOM Eternal: the ambient occlusion stays in 8 bits, the engine's code isn't the known one or can't be hooked");
   Resources::Upgrade::SetRules(rules);
   for (const auto& [name, entry] : {std::pair{"DoomEternal_SRInputs", "inputs_cs"}, {"DoomEternal_SRMotionBlur", "motion_blur_cs"}, {"DoomEternal_SRMask", "mask_cs"}, {"DoomEternal_SRExposure", "exposure_cs"}, {"DoomEternal_SROutput", "output_cs"}, {"DoomEternal_SRUpscale", "upscale_cs"}, {"DoomEternal_SRScene", "scene_cs"}})
      Shaders::Files::AddCustom({.name = name, .file = "Luma_DoomEternal_SRInputs.hlsl", .target = "cs_5_0", .entry = entry});
   for (const auto& [name, entry] : {std::pair{"DoomEternal_Hudless", "hudless_cs"}, {"DoomEternal_UiAlpha", "ui_alpha_cs"}})
      Shaders::Files::AddCustom({.name = name, .file = "Luma_DoomEternal_Hudless.hlsl", .target = "cs_5_0", .entry = entry});
   Shaders::Files::AddCustom({.name = "DoomEternal_ReflectionsOcclusion", .file = "Luma_DoomEternal_ReflectionsOcclusion.hlsl", .target = "cs_5_0", .entry = "occlusion_cs"});
   for (const auto& [name, entry] : {std::pair{"DoomEternal_ReflectionsBlurPrepare", "prepare_cs"}, {"DoomEternal_ReflectionsBlurShrink", "shrink_cs"}, {"DoomEternal_ReflectionsBlur", "blur_cs"}, {"DoomEternal_ReflectionsBlurResolve", "resolve_cs"}, {"DoomEternal_ReflectionsBlurResolveUndimmed", "resolve_undimmed_cs"}})
      Shaders::Files::AddCustom({.name = name, .file = "Luma_DoomEternal_ReflectionsBlur.hlsl", .target = "cs_5_0", .entry = entry});
   for (const auto& [name, entry] : DoomEternal::AO_SHADERS)
      Shaders::Files::AddCustom({.name = name, .file = "Luma_DoomEternal_AO.hlsl", .target = "cs_5_0", .entry = entry});
   for (const std::string_view name : DoomEternal::AO_TEXTURES)
      DB::RegisterRuntimeTexture(name, DB::Invalidation::SwapchainResize | DB::Invalidation::Idle);
   DB::RegisterRuntimeTexture("doom_eternal_ao_geo_ids", DB::Invalidation::SwapchainResize | DB::Invalidation::Idle);
   for (const auto name : {"doom_eternal_canvas", "doom_eternal_motion_vectors", "doom_eternal_depth", "doom_eternal_output", "doom_eternal_exposure", "doom_eternal_reactive", "doom_eternal_reactivity_even", "doom_eternal_reactivity_odd", "doom_eternal_before_blur", "doom_eternal_after_blur",
           "doom_eternal_undimmed_reflections", "doom_eternal_undimmed_mask", "doom_eternal_undimmed_occlusion", "doom_eternal_blur_signal", "doom_eternal_blur_surfaces", "doom_eternal_blur_planes", "doom_eternal_blurred_reflections", "doom_eternal_blurred_mask", "doom_eternal_blur_small_signal_0", "doom_eternal_blur_small_signal_1", "doom_eternal_blur_small_surfaces", "doom_eternal_blur_small_planes"})
      DB::RegisterRuntimeTexture(name, DB::Invalidation::SwapchainResize | DB::Invalidation::Idle);

   SetOptions(Options{
      .xegtao = !is_sandbox,
      .patching = {.patch_sync = PatchScene, .patch_ray_tracing = PatchRays},
      .swapchain = {.upgrade_buffer = true},
      // The final pass writes the game's code values, for a 2.2 display. It has scaled the scene by game / UI paper white (UI draw type 2).
      // The game's own HDR must stay off: its swapchain is PQ.
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .ui_draw_type = 2},
      // The engine sharpens its mips by itself with anti-aliasing ("r_taaNegativeLodBias")
      .sr = {.enable = !is_sandbox, .hdr = true, .inverted_depth = true, .mvs_jittered = false, .auto_exposure = false},
      .fg = {.enable = !is_sandbox},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      // A message box would take the game's mouse, and Core's Vulkan backend still asserts where it has no implementation
      .notifications = {.silent_asserts = true},
      .vulkan = {.upscalers = !is_sandbox}, // The device extensions that they need
      .supported_apis = {Api::Vulkan},
   });

   Events events = {.on_present = OnPresent, .on_draw_settings = DrawSettings};
   if (!is_sandbox)
      events.on_init_device = OnInitDevice;
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
   RegisterDevValues();
#endif
   SetEvents(events);
   SetEvents(Vulkan::Events{.on_shader_draw = {
                               {POST_PROCESS_CS, PostProcess},
                               {COPY_CS, Copy},
                               {FINAL_CS, Final},
                               {VIDEO, Video},
                               {VIDEO_ADDITIVE, DecodeVideo},
                               {REFRACTION_DOWNSAMPLE_CS, RefractionDownsample<2>},
                               {REFRACTION_DOWNSAMPLE_MIPS_CS, RefractionDownsample<4>},
                               {DOF_DOWNSAMPLE_CS, DepthOfField},
                               {DOF_COMPOSITE_CS, DepthOfFieldComposite},
                               {TRACED_COMPOSITE_CS, TracedComposite},
                               {DEPTH_DOWNSAMPLE_CS, KeepGeoIds},
                               {VELOCITY_FILL_CS, KeepVelocity},
                               {AO_CS, Occlusion},
                               {AO_TEMPORAL_CS, OcclusionTemporal},
                               {TAA_PLAIN_CS, Taa},
                               {TAA_IDS_CS, Taa},
                               {NO_TAA_CS, NoTaa},
                            },
      .on_destroy_image = OnDestroyImage});
   InstallVideos();
   if (!is_sandbox)
      InstallUpscalerHooks();

#if DEVELOPMENT
   static constexpr std::pair<std::string_view, std::span<const uint32_t>> NAMES[] = {
      {"Tonemap LUT CS", TONEMAP_LUT_CS},
      {"Post Process CS", POST_PROCESS_CS},
      {"Final CS", FINAL_CS},
      {"Post Process CS", SANDBOX_POST_PROCESS_CS},
      {"Final CS", SANDBOX_FINAL_CS},
      {"Video", SANDBOX_VIDEO},
      {"Exposure CS", EXPOSURE_CS},
      {"TAA CS", TAA_PLAIN_CS},
      {"TAA CS", TAA_IDS_CS},
      {"TAA CS", SANDBOX_TAA_CS},
      {"No TAA CS", NO_TAA_CS},
      {"No TAA CS", SANDBOX_NO_TAA_CS},
      {"Refraction Downsample CS", REFRACTION_DOWNSAMPLE_CS},
      {"Refraction Downsample Mips CS", REFRACTION_DOWNSAMPLE_MIPS_CS},
      {"Depth of Field Downsample CS", DOF_DOWNSAMPLE_CS},
      {"Depth of Field Composite CS", DOF_COMPOSITE_CS},
      {"AO CS", AO_CS},
      {"AO Temporal CS", AO_TEMPORAL_CS},
      {"AO CS", SANDBOX_AO_CS},
      {"AO Temporal CS", SANDBOX_AO_TEMPORAL_CS},
      {"Depth Downsample CS", DEPTH_DOWNSAMPLE_CS},
      {"Velocity Fill CS", VELOCITY_FILL_CS},
      {"Deferred Composite CS", DEFERRED_COMPOSITE_CS},
      {"Deferred Composite RT CS", TRACED_COMPOSITE_CS},
      {"Deferred Composite RT CS", SANDBOX_TRACED_COMPOSITE_CS},
      {"Reflections Upscale CS", REFLECTIONS_UPSCALE_CS},
      {"Motion Blur CS", MOTION_BLUR_CS},
      {"Screenshot", SCREENSHOT},
      {"Video", VIDEO},
      {"Video Additive", VIDEO_ADDITIVE},
   };
   for (const auto& [name, hashes] : NAMES)
      Shaders::Database::SetDebugName(name, hashes);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
