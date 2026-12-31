#include "Luma.hpp"
#include "Draw/Draw.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderOutputClamp.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"
#include "Trace/DebugDraw.hpp"
#include "Trace/Trace.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "UI/UI.hpp"

#include "Engine.hpp"
#include "SceneShaders.hpp"
#include "TaaInputs.hpp"
#include "Videos.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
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
using DoomEternal::SrFallback;
using Game::DrawResult;
using Game::Vulkan::Call;
using Resources::Database::Vulkan::Image;

namespace DB = Resources::Database;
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

   DoomEternal::FullSizeGate full_size;

   DoomEternal::UpscalerHistory upscaler_history;
   // For the overlay
   std::atomic<SrFallback> sr_fallback = SrFallback::None;
   std::atomic<int32_t> jitter_phase = -1;
};

namespace {
constexpr std::string_view DESCRIPTION =
   "Luma for \"DOOM Eternal\". Work in progress.\n"
   "Adds HDR in place of the game's own, which must stay off in the video settings.\n"
   "Replaces TAA with DLSS, FSR 3/4, XeSS or Luma TAA. The game's own NVIDIA DLSS must stay off for that.";
constexpr std::array<std::string_view, 7> CREDITS = {
   "Third Party:",
   "ImGui",
   "Luma Framework",
   "RenoDX (Ritsu)",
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
constexpr uint32_t AO_CS[] = {0xE16AF1A5, 0x84BF7890, 0x9CBF7A73,
   0x3DE5D7E5, 0xFCFF1070, 0xE00B13CA, 0x847A0B06, 0xD6F6F545, 0x857F45A1};
constexpr uint32_t AO_TEMPORAL_CS[] = {0x39ADDD18,
   0x650AC6A4, 0x707315D3};
constexpr uint32_t DEFERRED_COMPOSITE_CS[] = {0x338FAFC9, 0xD08C7194,
   0x5D2DDFE3, 0x88CCF319};
constexpr uint32_t DEFERRED_COMPOSITE_RT_CS[] = {0xE0BE29F7, 0xE222EDBB,
   0x99B6CBDB, 0xCB5CFFD7};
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
std::atomic<uint32_t> last_tonemap = UINT32_MAX / 2, last_video = UINT32_MAX / 2, last_taa = UINT32_MAX / 2, last_no_taa = UINT32_MAX / 2;

constexpr uint32_t POST_PROCESS_TARGET = 18, FINAL_CANVAS = 3, COPY_SOURCE = 1, COPY_TARGET = 2, DOF_SCENE = 1, DOF_TARGET = 2, TAA_SCENE = 2; // All in set 1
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
   std::atomic<uint32_t> fallback = 0; // With an upscaler, but the game's TAA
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
   return DB::GetTexture(device, name, size.x, size.y, format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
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
      target = PassTarget{.luma_pass = "DoomEternal_SRInputs", .mode = ViewMode::UnorderedAccess, .slot = 1};
   else if (MvDebugView == MV_VIEW_REACTIVE && draws_mask)
      target = PassTarget{.luma_pass = "DoomEternal_SRMask", .mode = ViewMode::UnorderedAccess, .slot = 0};
   Trace::DebugDraw::ShowMvView(MvDebugView, target);
}
#endif

// The engine's resolution scale moves every image between 100% and 70.7%, unless its limits say otherwise
safetyhook::InlineHook scale_limits;

// On each frame, so the game has its own again once no upscaler is active
void OnSetScaleLimits(void* scale, float minimum, float maximum)
{
   scale_limits.unsafe_call<void>(scale, DoomEternal::GetMinimumScale(minimum, maximum, scene_has_taa && SR::IsActive()), maximum);
}

struct TaaImages
{
   Image depth;
   Image opaque;
   Image velocity;
   Image scene;
   Image motion_blur; // The first target
   Image target; // The last target
};

std::optional<TaaImages> FindTaaImages(const Call& call, const Math::float4& tex_size)
{
   const auto find = [&call](uint32_t set, uint32_t binding) { return DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, set, binding); };
   // With the geometry's ids and the ghosting mask in between. The mask stays as it is: it only makes the game's TAA leave out the history of a pixel, for the
   // first frame after an upscaler.
   const bool has_ids = std::ranges::contains(TAA_IDS_CS, call.hashes[size_t(ShaderStage::Compute)]);
   TaaImages images = {.depth = find(0, 3), .opaque = find(0, 4), .velocity = find(1, 1), .scene = find(1, 2), .motion_blur = find(1, has_ids ? 4 : 3), .target = find(1, has_ids ? 8 : 5)};
   for (const Image* image : {&images.depth, &images.opaque, &images.velocity, &images.scene, &images.motion_blur, &images.target})
   {
      const Math::uint2 size = *image ? GetSize2D(*image) : Math::uint2();
      if (!*image || image->samples != VK_SAMPLE_COUNT_1_BIT || float(size.x) != tex_size.x || float(size.y) != tex_size.y)
         return std::nullopt;
   }
   images.depth.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   return images;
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

// What the game's R11G11B10_FLOAT couldn't hold, in place. Without the pass the scene stays as it is.
template <uint32_t Binding>
void CleanScene(const Call& call)
{
   if (const Image scene = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, Binding))
      Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DoomEternal_SRScene"_h, .outputs = {scene}, .groups = GetGroups(GetSize2D(scene))});
}

SrFallback DrawSuperResolution(const Call& call)
{
   auto& game = *call.device_data->game;
   const VkCommandBuffer commands = call.command_buffer;
   const uint64_t frame = GetFrame(call);
   DoomEternal::TaaInputs constants = {};
   DoomEternal::FrameState state = {.has_constants = ReadConstants(call, 0, &constants.view) && ReadConstants(call, 1, &constants.instance)};
   if (state.has_constants)
   {
      const std::scoped_lock lock(game.mutex);
      state.is_full_size = game.full_size.Pass({uint32_t(constants.instance.tex_size.x), uint32_t(constants.instance.tex_size.y)}, call.device_data->GetResolutions().output, bool(scale_limits));
   }
   const std::optional<uint32_t> phase = DoomEternal::FindJitterPhase(constants.view);
   game.jitter_phase = phase ? int32_t(*phase) : -1;
   const std::optional<DoomEternal::Projection> projection = DoomEternal::FindProjection(constants.view);
   const std::optional<TaaImages> images = FindTaaImages(call, constants.instance.tex_size);
   state.has_jitter = phase.has_value();
   state.has_inputs = projection && images;
   if (const SrFallback fallback = DoomEternal::FindFallback(state); fallback != SrFallback::None)
      return fallback;
   // Never an upscaler with its own auto exposure
   const Image exposure = DrawExposure(call);
   if (!exposure)
      return SrFallback::Exposure;

   const Math::uint2 size = GetSize2D(images->scene);
   const auto motion_vectors = GetTexture(call.device, "doom_eternal_motion_vectors"_h, size, VK_FORMAT_R16G16_SFLOAT);
   // The same one in every frame: the game alternates its TAA targets (DLSS Best Practices OUT-4)
   const auto output = GetTexture(call.device, "doom_eternal_output"_h, size, VK_FORMAT_R16G16B16A16_SFLOAT);
   if (!motion_vectors || !output)
      return SrFallback::Failed;
   if (motion_vectors->created)
      game.upscaler_history.Drop(); // Of another size
   const Camera camera = {.jitter_pixels = DoomEternal::GetJitter(*phase), .vert_fov = projection->vertical_fov, .near_plane = projection->near_plane, .far_plane = projection->far_plane};
   call.device_data->SetRenderResolution(size, &camera);
#if DEVELOPMENT
   ShowDebugView(DrawsMask(call.device));
#endif
   const std::array<Image, 2> sources = {images->depth, images->velocity};
   if (!Draw::Vulkan::DispatchCompute(commands, {.shader = "DoomEternal_SRInputs"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {images->motion_blur, *motion_vectors}, .groups = GetGroups(size)}))
      return SrFallback::Failed;

   const Image mask = DrawsMask(call.device) ? DrawReactiveMask(call, *images, constants, exposure, *motion_vectors) : Image();
   if (UsesMask(call.device))
   {
      if (!mask)
         return SrFallback::Failed;
      DB::TagResource(commands, DB::Sr::REACTIVE, mask);
   }
   DB::TagResource(commands, DB::Scene::DEPTH, images->depth);
   DB::TagResource(commands, DB::Scene::MOTION_VECTORS, *motion_vectors);
   DB::TagResource(commands, DB::Sr::COLOR, images->scene);
   DB::TagResource(commands, DB::Sr::EXPOSURE, exposure);
   DB::TagResource(commands, DB::Sr::OUTPUT, *output);
   const bool reset = game.upscaler_history.IsLost(frame);
   if (!SR::Draw(commands, {.output_size = size, .render_size = size, .reset = reset, .ignores_alpha = true})) // "output_cs" writes 1
      return SrFallback::Failed;
   const Image upscaled = *output;
   if (!Draw::Vulkan::DispatchCompute(commands, {.shader = "DoomEternal_SROutput"_h, .inputs = {.sources = {&upscaled, 1}}, .outputs = {images->target}, .groups = GetGroups(size)}))
      return SrFallback::Failed;
   sr_frames.upscaled++;
   sr_frames.resets += reset;
   return SrFallback::None;
}

// Whatever is missing, the game's TAA draws, and writes all of its targets again
DrawResult Taa(const Call& call)
{
   auto& game = *call.device_data->game;
   last_taa = 0;
   scene_has_taa = true;
   call.device_data->MarkPass(PassMarker::Taa);
   CleanScene<TAA_SCENE>(call); // For the game's TAA too: it divides by 2 + 0.95 * the largest channel, so below -2.1 a color turns white
   if (!SR::IsActive())
   {
      game.jitter_phase = -1;
      game.sr_fallback = SrFallback::None;
      return DrawResult::None;
   }
   const SrFallback fallback = DrawSuperResolution(call);
   game.sr_fallback = fallback;
   game.upscaler_history.End(fallback, GetFrame(call));
   if (fallback == SrFallback::None)
      return DrawResult::Replaced;
   sr_frames.fallback++;
   static std::atomic<uint32_t> logged = 0; // Each reason once
   const uint32_t bit = 1u << uint32_t(fallback);
   if (!(logged.fetch_or(bit) & bit))
      Log::Warning("DOOM Eternal: the game's TAA draws in place of the upscaler because of: {}", DoomEternal::SR_FALLBACK_NAMES[size_t(fallback)]);
   return DrawResult::None;
}

DrawResult NoTaa(const Call& call)
{
   last_no_taa = 0;
   scene_has_taa = false;
   CleanScene<TAA_SCENE>(call);
   return DrawResult::None;
}

// Not Draw::Vulkan::Copy, which draws: the game may dispatch these from any queue
bool CopyScene(const Call& call, const Image& scene, uint64_t name)
{
   const Math::uint2 size = GetSize2D(scene);
   const auto copy = GetTexture(call.device, name, size, scene.format);
   return copy && Draw::Vulkan::DispatchCompute(call.command_buffer, {.name = "Luma Copy", .shader = "Copy_CS"_h, .inputs = {.sources = {&scene, 1}}, .outputs = {*copy}, .groups = GetGroups(size)});
}

// Glass and heat haze blur the scene between the transparents, with a history of their own. It divides by 4 + relative luminance.
template <uint32_t Binding>
DrawResult RefractionDownsample(const Call& call)
{
   CleanScene<Binding>(call);
   return DrawResult::None;
}

// The depth of field's first pass. It blurs the scene in place, between the far and the near transparents: the reactive mask compares both sides of it.
// Its layers are 16 bit in the game too, so it would spread a negative color, whatever draws after it.
DrawResult DepthOfField(const Call& call)
{
   CleanScene<DOF_SCENE>(call);
   if (!SR::IsActive())
      return DrawResult::None;
   const Image scene = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, DOF_SCENE);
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
   const std::scoped_lock lock(exposures.mutex);
   exposures.history.Remove([image](const SceneExposure& exposure) { return exposure.automatic.image == image; });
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

DrawResult Final(const Call& call)
{
   const VkImage bound = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, FINAL_CANVAS).image;
   Image image;
   {
      auto& game = *call.device_data->game;
      const std::scoped_lock lock(game.mutex);
      // Not one of an older frame: a frame without a post process shows what the game has in its image. The present may have come since the post process.
      if (!game.canvas || game.canvas->game != bound || last_tonemap > 1 || (game.canvas->reader && game.canvas->reader != call.command_buffer))
         return DrawResult::None;
      game.canvas->reader = call.command_buffer;
      image = game.canvas->image;
   }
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
// first that is Luma's, for the game's own DLSS option too, instead of the 2.3 next to the executable.
int32_t OnStartNgx(uint64_t application, const wchar_t* data_path, void* instance, void* physical_device, void* device, const void* info, int32_t version)
{
   if (!info)
   {
      const std::wstring luma = System::Paths::GetRuntimeDirectory(L"DLSS", L"nvngx_dlss.dll").wstring();
      const std::wstring game = System::Modules::GetPath(nullptr).parent_path().wstring();
      const wchar_t* const paths[] = {luma.c_str(), game.c_str()};
      const NVSDK_NGX_FeatureCommonInfo with_paths = {.PathListInfo = {const_cast<const wchar_t**>(paths), uint32_t(std::size(paths))}};
      const int32_t result = ngx_start.unsafe_call<int32_t>(application, data_path, instance, physical_device, device, &with_paths, version);
      if (result == NVSDK_NGX_Result_Success)
         return result;
      Log::Warning("DOOM Eternal: NGX doesn't start with Luma's DLSS folder (0x{:08X}), so it starts as the game has it", uint32_t(result));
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

void InstallUpscalerHooks()
{
   if (!InstallHook<DoomEternal::SetScaleLimits>(DoomEternal::FindFunction<DoomEternal::SetScaleLimits>(DoomEternal::Patterns::SET_SCALE_LIMITS), &OnSetScaleLimits, &scale_limits))
      Log::Warning("DOOM Eternal: the resolution scaling can't be held at 100%, the upscalers need it off");
   if (!InstallHook<DoomEternal::StartNgx>(DoomEternal::FindFunction<DoomEternal::StartNgx>(DoomEternal::Patterns::START_NGX), &OnStartNgx, &ngx_start))
      Log::Warning("DOOM Eternal: the game's NGX start isn't known, DLSS runs on the game's own nvngx_dlss.dll");
}

// A fullscreen video is drawn into the UI's target and nothing is tonemapped. The final pass can't tell it from the UI by itself.
void OnPresent(DeviceData& device_data, IDXGISwapChain*)
{
   // No TAA tells the scene's size then
   if (!SR::IsActive() || last_taa >= RECENT_PRESENTS)
      device_data.SetRenderResolution(device_data.GetResolutions().output);
   Resources::LumaCBuffers::cb_luma_global_settings.GameSettings.IsVideo = last_video < RECENT_PRESENTS && last_tonemap >= RECENT_PRESENTS ? 1.f : 0.f;
   for (std::atomic<uint32_t>* const last : {&last_tonemap, &last_video, &last_taa, &last_no_taa})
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
   if (!SR::IsActive() || last_tonemap >= RECENT_PRESENTS)
      return;
   const SrFallback fallback = device_data.game->sr_fallback;
   if (last_taa >= RECENT_PRESENTS && last_no_taa < RECENT_PRESENTS)
      warn("The upscaler replaces the game's temporal anti-aliasing, which isn't running. In the game's video settings, turn anti-aliasing on and, on an NVIDIA GPU, the game's own DLSS off.");
   else if (last_taa < RECENT_PRESENTS && fallback == SrFallback::Scaled)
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
   UI::Widgets::Property("Super Resolution", std::format("{} frames, {} resets, {} of the game's TAA, now because of: {}", sr_frames.upscaled.load(), sr_frames.resets.load(), sr_frames.fallback.load(), DoomEternal::SR_FALLBACK_NAMES[size_t(game.sr_fallback.load())]));
   UI::Widgets::Property("Camera", std::format("phase {}, jitter {:.4f} {:.4f} px, vertical FOV {:.1f}, near {:.4f} m, far {:.0f} m", game.jitter_phase.load(), camera.jitter_pixels.x, camera.jitter_pixels.y, camera.vert_fov * DEGREES, camera.near_plane, camera.far_plane));
   UI::Widgets::Property("Reactive Mask", std::format("{} frames with a depth of field, {} recorded before it", sr_frames.blurred.load(), sr_frames.late_blurs.load()));
}

void RegisterDevValues()
{
   Trace::RegisterCounter("sr.upscaled_frames", &sr_frames.upscaled);
   Trace::RegisterCounter("sr.fallback_frames", &sr_frames.fallback);
   Trace::RegisterCounter("sr.resets", &sr_frames.resets);
   Trace::RegisterCounter("sr.blurred_frames", &sr_frames.blurred);
   Trace::RegisterCounter("sr.late_blurs", &sr_frames.late_blurs);
   Trace::RegisterValue("sr.game_taa", [] { return double(last_taa < RECENT_PRESENTS); });
   Trace::RegisterValue("sr.no_game_taa", [] { return double(last_no_taa < RECENT_PRESENTS); }); // Its own DLSS, or none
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

std::optional<std::string> VideoBoostDisabled()
{
   return Settings::Get<bool>("VideoAutoHDREnable") ? std::optional<std::string>() : "Enable Video AutoHDR first.";
}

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

   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);
   // The scene, its history, what's behind the water and glass, reflections, bloom, the particles' light and the post process' target. Core's patch of the
   // shaders that write them as storage images keeps the format's range. The 3D ones (light scattering, sky) stay the game's.
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R11G11B10_FLOAT}, .misdeclared_storage_shaders = {std::begin(COPY_CS), std::end(COPY_CS)}, .size_filters = Resources::Upgrade::SizeFilters::All});
   for (const auto& [name, entry] : {std::pair{"DoomEternal_SRInputs", "inputs_cs"}, {"DoomEternal_SRMask", "mask_cs"}, {"DoomEternal_SRExposure", "exposure_cs"}, {"DoomEternal_SROutput", "output_cs"}, {"DoomEternal_SRScene", "scene_cs"}})
      Shaders::Files::AddCustom({.name = name, .file = "Luma_DoomEternal_SRInputs.hlsl", .target = "cs_5_0", .entry = entry});
   for (const auto name : {"doom_eternal_canvas", "doom_eternal_motion_vectors", "doom_eternal_output", "doom_eternal_exposure", "doom_eternal_reactive", "doom_eternal_reactivity_even", "doom_eternal_reactivity_odd", "doom_eternal_before_blur", "doom_eternal_after_blur"})
      DB::RegisterRuntimeTexture(name, DB::Invalidation::SwapchainResize | DB::Invalidation::Idle);

   SetOptions(Options{
      .patching = {.patch_sync = PatchScene},
      .swapchain = {.upgrade_buffer = true},
      // The final pass writes the game's code values, for a 2.2 display. It has scaled the scene by game / UI paper white (UI draw type 2).
      // The game's own HDR must stay off: its swapchain is PQ.
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .ui_draw_type = 2},
      // The engine sharpens its mips by itself with anti-aliasing ("r_taaNegativeLodBias")
      .sr = {.enable = !is_sandbox, .hdr = true, .inverted_depth = true, .mvs_jittered = false, .auto_exposure = false},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      // A message box would take the game's mouse, and Core's Vulkan backend still asserts where it has no implementation
      .notifications = {.silent_asserts = true},
      .vulkan = {.upscalers = !is_sandbox}, // The device extensions that they need
      .supported_apis = {Api::Vulkan},
   });

   Events events = {.on_present = OnPresent, .on_draw_settings = DrawSettings};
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
      {"Deferred Composite CS", DEFERRED_COMPOSITE_CS},
      {"Deferred Composite RT CS", DEFERRED_COMPOSITE_RT_CS},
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
