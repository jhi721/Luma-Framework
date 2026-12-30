#include "Luma.hpp"
#include "AdaptiveScale.hpp"
#include "AlbedoPatch.hpp"
#include "AmbientOcclusion.hpp"
#include "Draw/Draw.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Effects/LowLatency/LowLatency.hpp"
#include "Effects/SMAA/Vulkan/VulkanSmaa.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Effects/XeGTAO/Vulkan/VulkanXeGTAO.hpp"
#include "Engine.hpp"
#include "GlassPatch.hpp"
#include "NativeDlss.hpp"
#include "PauseState.hpp"
#include "RayGuides.hpp"
#include "RayHitPatch.hpp"
#include "RayJitterPatch.hpp"
#include "ResolutionScale.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "ScaledShaders.hpp"
#include "SceneShaders.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderOutputClamp.hpp"
#include "TaaInputs.hpp"
#include "Trace/DebugDraw.hpp"
#include "Trace/Trace.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "UI/UI.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <expected>
#include <format>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Luma;
using Game::DrawResult;
using Game::Vulkan::Call;
using Resources::Database::Vulkan::Image;
using Youngblood::AoFallback;
using Youngblood::GuideRefusal;
using Youngblood::SrFallback;
namespace SR = Effects::SR;
namespace FG = Effects::FG;
namespace DB = Resources::Database;

// Why the scene can't be scaled, until the game restarts
enum class ScaleRefusal : uint8_t
{
   None,
   Engine,
   Variables,
   JitterPhases,
   Bindings,
   Count,
};

constexpr auto SCALE_REFUSAL_NAMES = std::to_array<std::string_view>({"none", "the engine's code isn't the known one", "the engine doesn't take a console variable", "the engine's jitter can't be changed", "a pass of the game's can't be given Luma's images"});
static_assert(SCALE_REFUSAL_NAMES.size() == size_t(ScaleRefusal::Count));

// Of the game's SSDO that Luma's occlusion stands in for, until the composite
struct AoRequest
{
   Youngblood::AoView view;
   Youngblood::AoFrame frame;
   Math::float2 velocity_scale;
   Image normals;
   Image specular; // Its alpha is the smoothness
   Image velocity; // Null if no pass of the frame had it
};

struct Luma::Game::GameDeviceData
{
   // Written where the game records its frame
   Image depth; // The scene's, from the TAA, or from what stands in for it, to the SMAA
   uint64_t depth_frame = 0;
   Image velocity; // The scene's, from the game's map of its largest ones, to the SSDO
   uint64_t velocity_frame = 0;
   std::optional<AoRequest> occlusion;
   Youngblood::AoHistory occlusion_history;
   uint64_t occlusion_retry_frame = 0; // The game's SSDO draws until then, after a pass that failed
   Image albedo; // The scene's, from the environment's light to the composite
   uint64_t albedo_frame = 0;
   uint32_t albedo_thread = 0; // That recorded it
   Youngblood::GuideSlot guides; // Ray Reconstruction's
   bool has_blur_guide = false; // It has the one of the depth of field, since the last frame with that
   bool replaces_smaa = false; // From the game's SMAA edges to its blend
   uint64_t upscaled_frame = 0; // 0: never
   uint64_t generation_frame = 0; // The last one with frame generation's inputs, 0: never
   std::atomic<bool> generates = false; // This frame has them, until its final pass
   uint64_t exposure_frame = 0; // 0: never
   uint64_t reactivity_frame = 0; // 0: never
   uint32_t reactivity_index = 0; // Of REACTIVITY_TEXTURES, the last one that was written
   Math::uint2 reactivity_size; // Of the scene in it
   VkImage depth_of_field_scene = VK_NULL_HANDLE; // What the depth of field drew into this frame, null without it
   Math::uint2 scene_copy_size; // Of that image's copy from before it, an x of 0 without one
   bool has_outlines = false; // The copy has the outlines too
   std::atomic<uint32_t> fallbacks = 0; // The TAAs in a row that the game drew in place of an upscaler
   VkImage accumulation = VK_NULL_HANDLE; // The TAA's target in the last upscaled frame below 100%
   Math::float2 upscaled_fraction; // Of the output, the scene of that frame

   // For the overlay
   std::atomic<SrFallback> sr_fallback = SrFallback::None; // Of frame generation too, without an upscaler
   std::atomic<int32_t> jitter_phase = -1;
   std::atomic<uint32_t> smaa_frames = 0;
   std::atomic<uint32_t> smaa_predicated = 0;
};

namespace {
constexpr std::string_view DESCRIPTION =
   "Luma for \"Wolfenstein: Youngblood\" is developed by DristoforColumb and is open source and free.\n"
   "It adds HDR, replaces the game's TAA with DLSS, FSR 3/4, XeSS or Luma TAA upscaling, its SMAA with Luma's own and its Directional Occlusion with XeGTAO, and adds DLSS, FSR and XeSS frame generation.\n"
   "Set Anti Aliasing in the game's video settings to TSSAA (8TX) for DLSS, FSR, XeSS and Luma TAA, or to SMAA for Luma's SMAA, and enable Directional Occlusion for XeGTAO.\n"
   "Luma's DLSS takes the place of the game's own, which stays off while Luma is installed.\n"
   "Leave Deferred Rendering off in the game's video settings: Luma doesn't support it. Ray Tracing works, and turns it off by itself.\n"
   "With Ray Tracing, DLSS Ray Reconstruction can replace the game's blur of the reflections.\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "SMAA (Iryoku)", "XeGTAO (Intel)", "AMD FidelityFX (RCAS + FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS"};
constexpr Game::Link LINKS[] = {{"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};

// The exe picks one of the shader sets in the game's archive by the GPU: NVIDIA without shading rate images and other vendors, AMD,
// AMD with half floats, NVIDIA with shading rate images
// Those with a draw callback, each hash once
constexpr std::array<uint32_t, 4> TONEMAP_CS = {0xDE5E2D30, 0x5F143164, 0xB70995A7, 0xC4CF9033}; // The last two through a surveillance camera
constexpr std::array<uint32_t, 1> VIDEO = {0x0AA77EF3};
constexpr std::array<uint32_t, 1> SHADING_RATE_DATA_CS = {0x7F8040E4};
constexpr std::array<uint32_t, 1> PARTICLE_DISTORTION = {0xCB77EBDA};
constexpr std::array<uint32_t, 3> TAA_CS = {0x4EA08093, 0x436C729C, 0x170E40EF};
constexpr std::array<uint32_t, 1> DEPTH_OF_FIELD = {0x3A85DD2C}; // Its first pass, a downsample, before the TAA
// Between the depth of field and the TAA: outlines, and with 18 view constants the glows of a cinematic
constexpr std::array<uint32_t, 4> PRE_TAA_COMPOSITE_CS = {0x3A8EB794, 0x5E9D63B3, 0x9D0ECD54, 0x87C912BB};
constexpr std::array<uint32_t, 2> PRE_TAA_GLOWS_CS = {0x0D460C76, 0x2D0A8EF1};
constexpr std::array<uint32_t, 1> VELOCITY_TILES_CS = {0x64BA883D}; // Before the opaque scene
constexpr std::array<uint32_t, 1> WATER_VERTICES_CS = {0x1DC08376};
constexpr std::array<uint32_t, 2> NO_TAA_CS = {0x2C469F2E, 0x46EADC2C}; // In its place with another anti-aliasing mode
constexpr std::array<uint32_t, 2> NATIVE_DLSS_CS = {0xA9C7A932, 0x7879F5D3}; // In its place with the game's own DLSS, which upscales after the tonemap
// At low, medium and high quality
constexpr std::array<uint32_t, 6> SSDO_CS = {0xAF2AFFB4, 0xB4BA8F3A, 0x1501BAE4, 0x0C28DFD3, 0xB7078CCA, 0xC207B222};
constexpr std::array<uint32_t, 3> SSDO_TAA = {0x124039C2, 0x221FDD15, 0x2773CCA0};
constexpr uint32_t TRACED_COMPOSITE_CS = 0x926CEA19;
constexpr std::array<uint32_t, 4> DEFERRED_COMPOSITE_CS = {0xAF4F670A, 0xCA9B6979, 0x2C297483, TRACED_COMPOSITE_CS}; // With ray traced reflections the last one. The only reader of the SSDO, in forward rendering too
constexpr std::array<uint32_t, 3> ENVIRONMENT_PROBES_CS = {0xF14CB11B, 0x22C8E20E, 0x95CB39C8}; // Between the opaque scene and the composite
// The game's SMAA, after the tonemap: from its image into another one, which the final pass reads then
constexpr std::array<uint32_t, 2> SMAA_EDGES = {0x822E99BC, 0xF815700F};
constexpr std::array<uint32_t, 1> SMAA_WEIGHTS = {0x2BEC8514};
constexpr std::array<uint32_t, 1> SMAA_BLEND = {0x6554362C};
constexpr std::array<uint32_t, 1> FXAA = {0xF889AB47};
constexpr std::array<uint32_t, 1> MOTION_BLUR_CS = {0x12961DB1};
constexpr std::array<uint32_t, 1> MOTION_BLUR_HIGH_CS = {0xD2FA0561};
constexpr std::array<uint32_t, 1> MOTION_BLUR_LOW_CS = {0x508F3CA6};
constexpr std::array<uint32_t, 2> FINAL = {0x0A1B1723, 0x615A6402};
constexpr std::array<uint32_t, 2> FINAL_CS = {0x0B5F7E93, 0x6F31482C};
// UI panels over the last tonemapped image
constexpr std::array<uint32_t, 1> UI_FROSTED_GLASS = {0xE3EA8B32};
constexpr std::array<uint32_t, 2> UI_BLUR = {0x88F2FF2A, 0x86E1B596};
constexpr std::array<uint32_t, 1> UI_DEPTH_CULLED = {0x77AE3D17};
// Ray traced reflections: declared as R11G11B10_FLOAT, the image has an alpha with the depth that the composite blurs them by
constexpr uint32_t REFLECTIONS_RAYGEN = 0xA36503BF;
#if DEVELOPMENT
constexpr std::array<uint32_t, 1> EXPOSURE_CS = {0xB327A2F2};
constexpr std::array<uint32_t, 2> SSR_CS = {0x3554C183, 0x7FB43BE0};
constexpr std::array<uint32_t, 2> DEPTH_OF_FIELD_TAA = {0xCC2EA9AB, 0xB20360FE};
constexpr std::array<uint32_t, 1> DEPTH_UPSAMPLE = {0x1B6807AC};
#endif

// The scene's R11G11B10_FLOAT kept no negative values. NaN gives 0 too: in the scene it would spread through the TAA's history and the bloom.
std::optional<std::vector<uint8_t>> ClampScene(uint32_t hash, std::span<const uint8_t> code)
{
   const uint32_t outputs = Youngblood::GetSceneOutputs(hash);
   return outputs != 0 ? Shaders::Patching::ClampOutput0(code, Shaders::Patching::OutputClamp::Floor, 0xF, outputs) : std::nullopt;
}

std::optional<std::vector<uint8_t>> PatchScene(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   if (stage != ShaderStage::Pixel || !Youngblood::MayCountPixels(hash))
      return std::nullopt;
   std::optional<std::vector<uint32_t>> words = Youngblood::PatchScaledShader(Shaders::Spirv::GetWords(code), hash);
#if DEVELOPMENT
   if (std::ranges::contains(Youngblood::GLASS_SHADERS, hash))
   {
      if (std::optional<std::vector<uint32_t>> with_layers = Youngblood::PatchGlass(words ? std::span<const uint32_t>(*words) : Shaders::Spirv::GetWords(code), hash))
         words = std::move(with_layers);
      else
         Log::Warning("Youngblood: the glass of {:08X} can't tell its reflections from another pane's, the shader isn't as expected", hash);
   }
#endif
   if (std::optional<std::vector<uint32_t>> with_albedo = Youngblood::PatchAlbedo(words ? std::span<const uint32_t>(*words) : Shaders::Spirv::GetWords(code), hash))
      words = std::move(with_albedo);
   if (!words)
      return ClampScene(hash, code);
   const std::span<const uint8_t> patched(reinterpret_cast<const uint8_t*>(words->data()), words->size() * sizeof(uint32_t));
   std::optional<std::vector<uint8_t>> clamped = ClampScene(hash, patched);
   return clamped ? std::move(clamped) : std::optional(std::vector(patched.begin(), patched.end()));
}

std::optional<std::vector<uint32_t>> PatchRays(uint32_t hash, std::span<const uint32_t> code)
{
   if (std::ranges::contains(Youngblood::LIT_HIT_SHADERS, hash))
   {
      std::optional<std::vector<uint32_t>> lit = Youngblood::PatchHitView(code, hash);
      if (lit)
      {
         lit = Youngblood::PatchHitAmbient(*lit, hash);
      }
#if DEVELOPMENT
      if (lit)
      {
         lit = Youngblood::PatchHitLights(*lit, hash);
      }
#endif
      if (lit)
         return lit;
      Log::Warning("Youngblood: what the rays of {:08X} hit is lit as in the game, the shader isn't as expected", hash);
      return std::nullopt;
   }
   if (!std::ranges::contains(Youngblood::RAY_SHADERS, hash))
      return std::nullopt;
   std::optional<std::vector<uint32_t>> patched = Youngblood::PatchRayJitter(code, hash);
   if (!patched)
      Log::Warning("Youngblood: the rays of {:08X} don't follow the jitter for Ray Reconstruction, the shader isn't as expected", hash);
   if (std::optional<std::vector<uint32_t>> with_offset = Youngblood::PatchRayOffset(patched ? std::span<const uint32_t>(*patched) : code, hash))
      patched = std::move(with_offset);
   else
      Log::Warning("Youngblood: the rays of {:08X} start as far from the surface as the game's, the shader isn't as expected", hash);
#if DEVELOPMENT
   if (std::optional<std::vector<uint32_t>> with_lobe = Youngblood::PatchRayLobe(patched ? std::span<const uint32_t>(*patched) : code, hash))
      patched = std::move(with_lobe);
   else if (hash == Youngblood::RAY_SHADERS[0])
      Log::Warning("Youngblood: the rays of {:08X} take the game's part of their directions, the shader isn't as expected", hash);
   if (std::optional<std::vector<uint32_t>> with_noise = Youngblood::PatchRayNoise(patched ? std::span<const uint32_t>(*patched) : code, hash))
      patched = std::move(with_noise);
   else if (hash == Youngblood::RAY_SHADERS[0])
      Log::Warning("Youngblood: the rays of {:08X} take the game's random numbers, the shader isn't as expected", hash);
   if (std::optional<std::vector<uint32_t>> with_distance = Youngblood::PatchGlassRays(patched ? std::span<const uint32_t>(*patched) : code, hash))
      patched = std::move(with_distance);
   else if (hash == Youngblood::GLASS_RAY_SHADER)
      Log::Warning("Youngblood: the rays of {:08X} don't tell the glass whose they are, the shader isn't as expected", hash);
#endif
   return patched;
}

// Not the atlases of the light on particles, 4096x2048 or 8192x4096: twice the memory for nothing anyone can see
bool FilterUpgrade(const Resources::Upgrade::TextureInfo& texture, bool)
{
   return !(texture.width >= 2048 && texture.width == texture.height * 2 && std::has_single_bit(texture.width));
}

// How many presents ago the game last drew each. It records on several threads, so a frame's draws can end up around the next present.
struct LastDraws
{
   std::atomic<uint32_t> tonemap = 0;
   std::atomic<uint32_t> taa = 0;
   std::atomic<uint32_t> video = UINT32_MAX / 2;
   std::atomic<uint32_t> shading_rate = UINT32_MAX / 2;
   std::atomic<uint32_t> occlusion = 0; // The SSDO, off in the game's settings if only the composite draws
   std::atomic<uint32_t> composite = UINT32_MAX / 2;
   std::atomic<uint32_t> traced_composite = UINT32_MAX / 2; // With ray traced reflections
   std::atomic<bool> is_composite_traced = false; // In the last frames that had one, however long ago: a loading screen, a video or the menu has none
   std::atomic<uint32_t> native_dlss = UINT32_MAX / 2;
} last_draws;

constexpr uint32_t RECENT_PRESENTS = 3;

template <std::atomic<uint32_t> LastDraws::* LAST>
DrawResult MarkDrawn(const Call&)
{
   last_draws.*LAST = 0;
   return DrawResult::None;
}

// An old distortion that one material still has ("dripping"), blended into the scene by the target's alpha: (1 - alpha) of it over alpha of the
// scene. R11G11B10_FLOAT has an alpha of 1, so the game shows nothing of it. The upgraded scene's alpha is whatever was drawn there.
DrawResult SkipParticleDistortion(const Call&)
{
   return DrawResult::Skip;
}

// ---- Shared by Luma's passes ----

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

ShaderStage GetStage(const Call& call)
{
   return call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
}

template <typename Value>
bool ReadConstants(const Call& call, uint32_t set, Value* value)
{
   return DB::Vulkan::ReadBoundCBuffer(call.command_buffer, GetStage(call), set, 0, std::as_writable_bytes(std::span(value, 1)));
}

// For a log that tells each reason once
template <typename Reason>
bool IsFirst(std::atomic<uint32_t>* logged, Reason reason)
{
   const uint32_t bit = 1u << uint32_t(reason);
   return !(logged->fetch_or(bit) & bit);
}

// An image that an earlier pass had bound, in the layout it has now. Null if it doesn't have the size.
Image FollowImage(const Call& call, Image image, Math::uint2 size)
{
   const auto [dispatch, recorded] = Tracking::Vulkan::FindCommandBuffer(call.command_buffer);
   if (!image || !recorded || image.samples != VK_SAMPLE_COUNT_1_BIT || GetSize2D(image) != size)
      return {};
   image.layout = Tracking::Vulkan::FindLayout(*dispatch->objects, recorded->state, image.image, image.range).value_or(image.layout);
   return image;
}

// For the overlay and the dev values
struct
{
   std::atomic<uint32_t> upscaled = 0;
   std::atomic<uint32_t> fallback = 0; // With an upscaler, but the game's TAA
   std::atomic<uint32_t> resets = 0;
} sr_frames;

// Frame generation's
struct
{
   std::atomic<bool> can_run = false; // In this session: the device was made with it on
   std::atomic<bool> has_inputs = false; // Of the last TAA
   std::atomic<uint32_t> hudless_frames = 0;
   std::atomic<float> target_fps = 0.f; // The adaptive scale's, before the generated frames. 0 without one.
   std::atomic<float> async_post_process = -1.f; // The engine's variable in the last frame, -1: not known
} frame_generation;

std::atomic<uint32_t> guided_frames = 0; // With Ray Reconstruction's guides

// The rest of its frames, for the overlay and the dev values
struct
{
   std::array<std::atomic<uint32_t>, size_t(GuideRefusal::Count)> counts = {};
   std::atomic<GuideRefusal> last = GuideRefusal::None;
   std::atomic<uint32_t> early_taas = 0; // Not one of them: with guides, but recorded before their composite
} guide_refusals;

// `describe`: the values that decided it, for the log
template <typename Describe>
void RefuseGuides(GuideRefusal reason, Describe&& describe)
{
   static std::atomic<uint32_t> logged = 0;
   guide_refusals.counts[size_t(reason)]++;
   guide_refusals.last = reason;
   if (IsFirst(&logged, reason))
      Log::Info("Youngblood: a frame without Ray Reconstruction's guides: {}. {}", Youngblood::GUIDE_REFUSAL_NAMES[size_t(reason)], describe());
}

// DLSS Ray Reconstruction, only for what it can denoise
bool DenoisesReflections()
{
   return last_draws.is_composite_traced && SR::IsRayReconstructionActive();
}

#if DEVELOPMENT
int32_t RRRayJitter = 1, RROpaqueColor = 1, RRBlurGuide = 1, RTRayOffset = 1, RTFilterFix = 1; // 0 or 1
int32_t RTHitView = 1, RTHitAmbient = 1, RTFilterSurface = 1; // 0 or 1
int32_t RTAllLights = 0, RRWideLobe = 0, RTFilterSky = 0, RTEvenNoise = 0, RTGlassLayers = 0; // 0 or 1. Only Development builds have them.
int32_t RRMatrices = 0; // MatrixOrder
#else
constexpr int32_t RRRayJitter = 1, RROpaqueColor = 1, RRBlurGuide = 1, RTRayOffset = 1, RTFilterFix = 1;
constexpr int32_t RTHitView = 1, RTHitAmbient = 1, RTFilterSurface = 1;
constexpr int32_t RTAllLights = 0, RRWideLobe = 0, RTFilterSky = 0, RTEvenNoise = 0, RTGlassLayers = 0;
#endif

// Turned on during a session, it only starts with the next one: until then nothing would read its images
bool CanGenerate()
{
   return frame_generation.can_run && FG::ShouldGenerate();
}

Youngblood::PauseLocation pause_location; // From the first device on

// ---- The scene below the output's size ----

float RenderScale = 1.f;
// With the game's Resolution Scale set to Adaptive, in the place of the one above
int32_t AdaptiveTargetFps = 60; // The engine's own
float AdaptiveMinScale = Youngblood::MIN_RENDER_SCALE;
#if DEVELOPMENT
int32_t AdaptivePattern = 0; // ScalePattern
int32_t WaitAtFrameStart = 1; // 0: Core waits after the present, as in a game that doesn't tell where its frames start
constexpr std::array<std::string_view, 7> PATTERN_LABELS = {"Off", "Minimum", "100%", "A step each frame", "Minimum and 100% every 8 frames", "Minimum and 100% in turns", "Another one each frame"};
static_assert(std::size(PATTERN_LABELS) == size_t(Youngblood::ScalePattern::Count));
#endif

// What Luma asks the engine for
struct EngineScale
{
   Math::float2 fraction; // An x of 0: nothing, the scene has the engine's own
   float mip_bias = 0.f;
   uint32_t jitter_phases = Youngblood::JITTER_PHASES;
   Math::float2 min_fraction; // Of an adaptive one. An x of 0: it's fixed.
};

struct
{
   std::optional<Youngblood::Engine> engine; // From the first device on
   std::atomic<ScaleRefusal> refusal = ScaleRefusal::None;
   std::atomic<bool> adaptive = false; // The game's setting
   std::atomic<std::optional<bool>> can_upscale; // By the game's settings. None until they are read.
   std::atomic<SR::Type> upscaler = SR::Type::None; // At the last present
   std::mutex mutex;
   EngineScale asked; // From the engine's main thread. Guarded by "mutex".
   // Of the TAA's last draw
   std::atomic<Math::uint2> output_size; // 0: none yet
   std::atomic<Math::uint2> render_size;
} scaling;

EngineScale GetEngineScale()
{
   std::scoped_lock lock(scaling.mutex);
   return scaling.asked;
}

void RefuseScale(ScaleRefusal reason, std::string_view detail = {})
{
   ScaleRefusal none = ScaleRefusal::None;
   if (scaling.refusal.compare_exchange_strong(none, reason))
      Log::Warning("Youngblood: Render Scale stays at 100%: {}{}{}", SCALE_REFUSAL_NAMES[size_t(reason)], detail.empty() ? "" : ", ", detail);
}

// The engine's variables are out of reach
void RefuseEngine(ScaleRefusal reason, std::string_view detail)
{
   RefuseScale(reason, detail);
   static std::atomic<bool> logged = false;
   if (frame_generation.can_run && !logged.exchange(true))
      Log::Warning("Youngblood: the game's asynchronous post process can't be turned off, frame generation may not run");
}

// Intel's guide has log2(ratio) for XeSS, NVIDIA's and AMD's one level less
float GetMipBias(SR::Type upscaler, float ratio)
{
   return std::log2(ratio) - (upscaler == SR::Type::XeSS ? 0.f : 1.f);
}

// Of the output, once per frame on the engine's main thread
float UpdateAdaptiveRatio(Youngblood::AdaptiveScale& scale)
{
   using Clock = std::chrono::steady_clock;
   static Clock::time_point last_frame;
   const Clock::time_point now = Clock::now();
   const float frame_ms = std::chrono::duration<float, std::milli>(now - std::exchange(last_frame, now)).count();
#if DEVELOPMENT
   static uint32_t pattern_frame = 0;
   if (AdaptivePattern != 0)
      return Youngblood::GetPatternRatio(Youngblood::ScalePattern(AdaptivePattern), pattern_frame++, AdaptiveMinScale);
   pattern_frame = 0;
#endif
   constexpr float MILLISECONDS = 1e-3f;
   const float gpu_ms = float(std::atomic_ref(*scaling.engine->gpu_time).load(std::memory_order_relaxed)) * MILLISECONDS;
   // Without inputs, as in the pause menu, nothing is limited: the last limit stays, or the higher target could lower the scale until the game goes on
   static float fps_limit = 0.f;
   static uint32_t multiplier = 1;
   if (const FG::RuntimeInfo generation = FG::GetRuntimeInfo(); generation.has_depth || !CanGenerate())
   {
      fps_limit = generation.fps_limit;
      multiplier = generation.requested_multiplier;
   }
   const float target_fps = Youngblood::GetRenderedTarget(float(AdaptiveTargetFps), fps_limit, multiplier);
   frame_generation.target_fps = target_fps;
   return scale.Update(gpu_ms, frame_ms, {.target_ms = 1000.f / target_fps, .min_ratio = AdaptiveMinScale, .generates = CanGenerate()});
}

#if DEVELOPMENT
// The first frame that turns the camera after it stood still, to measure from a mouse event that a script sends
struct
{
   std::atomic<bool> is_next = false; // It's presented next
   std::atomic<double> present_ms = 0.0; // The clock's time at its present call
} first_turn;

// At each frame's TAA, one after the other
void FindTurn(const Camera& camera)
{
   static std::array<float, 16> last = {};
   static uint32_t still_frames = 0;
   float change = 0.f;
   for (const size_t i : {0, 1, 2, 4, 5, 6, 8, 9, 10}) // The rotation
      change = std::max(change, std::abs(camera.world_to_view[i] - last[i]));
   std::ranges::copy(camera.world_to_view, last.begin());
   constexpr float TURNED = 0.0005f; // In radians, about
   constexpr uint32_t STILL_FRAMES = 6;
   if (change > TURNED && still_frames >= STILL_FRAMES)
      first_turn.is_next = true;
   still_frames = change > TURNED ? 0 : still_frames + 1;
}
#endif

// On the engine's main thread, right before it reads the input
void OnFrameStart()
{
#if DEVELOPMENT
   if (WaitAtFrameStart == 0)
      return;
#endif
   Effects::LowLatency::StartGameFrame();
}

// On the engine's main thread, before it sets up a frame: the only place that writes its variables. They and the jitter are this frame's, the scale is
// the next one's.
void OnEngineFrame()
{
   static Youngblood::CVars cvars;
   static Youngblood::ScaleControl control;
   static uint32_t scaled_frames = 0;
   static Youngblood::AdaptiveScale adaptive_scale;
   static Youngblood::HeldRatio mip_ratio;
   static const bool found = cvars.Find(*scaling.engine);
   if (!found)
   {
      RefuseEngine(ScaleRefusal::Variables, "one is missing");
      return;
   }
   const bool adaptive = cvars.IsAdaptive();
   scaling.adaptive = adaptive;
   // The game's own DLSS draws in the TAA's place
   const bool can_upscale = cvars.CanUpscale() && last_draws.native_dlss >= RECENT_PRESENTS;
   scaling.can_upscale = can_upscale;
   const Math::uint2 size = scaling.output_size;
   const SR::Type upscaler = scaling.upscaler;
   // Not before a TAA that Luma saw. At 100% too: the engine's own scale would leave nothing to upscale to.
   const bool upscales = size.x != 0 && upscaler != SR::Type::None && scaling.refusal == ScaleRefusal::None && Settings::IsEnabled() && SR::IsActive() && can_upscale;
   EngineScale asked;
   Youngblood::WantedCVars wanted;
   if (upscales)
   {
      const float ratio = adaptive ? UpdateAdaptiveRatio(adaptive_scale) : RenderScale;
      const float held_ratio = adaptive ? mip_ratio.Update(ratio) : ratio;
      // As many phases as the lowest scale needs: another count at each step would break the sequence
      asked = {.fraction = Youngblood::FindFractions(size, ratio), .mip_bias = GetMipBias(upscaler, held_ratio), .jitter_phases = Youngblood::GetScaledJitterPhases(adaptive ? AdaptiveMinScale : ratio)};
      if (adaptive)
         asked.min_fraction = Youngblood::FindFractions(size, AdaptiveMinScale);
      wanted = Youngblood::GetWanted({.fraction = asked.fraction, .ratio_bias = std::log2(held_ratio), .mip_bias = asked.mip_bias, .adaptive = adaptive, .query_threshold = control.GetOwn(cvars, Youngblood::CVar::QueryThreshold)});
   }
   uint32_t ray_changes = 0;
   if (last_draws.is_composite_traced && Settings::IsEnabled())
   {
      ray_changes = (RTRayOffset != 0 ? Youngblood::RAY_CHANGE_OFFSET : 0) | (RTAllLights != 0 ? Youngblood::RAY_CHANGE_LIGHTS : 0) | (RTHitView != 0 ? Youngblood::RAY_CHANGE_VIEW : 0) | (RTHitAmbient != 0 ? Youngblood::RAY_CHANGE_AMBIENT : 0) | (RTGlassLayers != 0 ? Youngblood::RAY_CHANGE_GLASS : 0);
      if (RTAllLights != 0)
      {
         wanted[size_t(Youngblood::CVar::KeepLights)] = 1.f;
      }
   }
   if (can_upscale && DenoisesReflections())
   {
      asked.jitter_phases = Youngblood::RAY_JITTER_PHASES; // NVIDIA's least at any scale, and the engine's most
      wanted[size_t(Youngblood::CVar::ShadingRate)] = 0.f; // It needs each pixel's own guides
      if (RRRayJitter != 0)
      {
         ray_changes |= Youngblood::RAY_CHANGE_JITTER;
      }
      if (RRWideLobe != 0)
      {
         ray_changes |= Youngblood::RAY_CHANGE_LOBE;
      }
   }
   else if (RTEvenNoise != 0 && last_draws.is_composite_traced && Settings::IsEnabled())
   {
      ray_changes |= Youngblood::RAY_CHANGE_NOISE; // Ray Reconstruction wants white noise
   }
   if (ray_changes != 0)
   {
      wanted[size_t(Youngblood::CVar::ReflectionsBlurRadius)] = Youngblood::MarkRays(control.GetOwn(cvars, Youngblood::CVar::ReflectionsBlurRadius), ray_changes);
   }
   if (!upscales || !adaptive)
   {
      adaptive_scale = {};
      mip_ratio = {};
      frame_generation.target_fps = 0.f;
   }
   // The last scaled frame is still to be drawn after Luma stopped asking for it
   constexpr uint32_t FRAMES_IN_FLIGHT = 2;
   const Math::float2 drawn = Youngblood::luma_scale.drawn;
   if ((upscales && Youngblood::IsScaled(asked.fraction)) || (drawn.x > 0.f && Youngblood::IsScaled(drawn)))
      scaled_frames = FRAMES_IN_FLIGHT;
   else if (scaled_frames > 0)
      scaled_frames--;
   if (scaled_frames > 0)
      wanted[size_t(Youngblood::CVar::AsyncPostProcess)] = wanted[size_t(Youngblood::CVar::ShadingRate)] = 0.f;
   // Whatever becomes of the scale. The game's asynchronous post process presents from a queue without graphics: one such present, with generation off
   // too, and Core generates nothing more until the game restarts.
   Youngblood::WantedCVars kept;
   if (frame_generation.can_run)
      wanted[size_t(Youngblood::CVar::AsyncPostProcess)] = kept[size_t(Youngblood::CVar::AsyncPostProcess)] = 0.f;

   const auto give_up = [&](ScaleRefusal reason) {
      RefuseScale(reason);
      asked = {};
      Youngblood::TakeShadingRate(&kept);
      control.Update(cvars, kept);
   };
   Youngblood::TakeShadingRate(&wanted);
   if (!control.Update(cvars, wanted))
      give_up(ScaleRefusal::Variables);
   if (!Youngblood::SetJitterPhases(*scaling.engine, asked.jitter_phases))
      give_up(ScaleRefusal::JitterPhases);
   frame_generation.async_post_process = cvars.Get(Youngblood::CVar::AsyncPostProcess);
   Youngblood::luma_scale.asked = asked.fraction;
   Youngblood::detail.water_half_width = cvars.GetWaterHalfWidth();
   Youngblood::detail.has_full_water = asked.fraction.x > 0.f && (adaptive || Youngblood::IsScaled(asked.fraction));
   std::scoped_lock lock(scaling.mutex);
   scaling.asked = asked;
}

// The last tonemapped images of the output's size, though the engine still tells their readers its fraction. The UI reads them on another thread
// than the tonemap's.
struct
{
   std::mutex mutex;
   Youngblood::ImageSet<4> images;
} full_images;

uint64_t GetHandle(const Image& image)
{
   return reinterpret_cast<uint64_t>(image.image);
}

void SetFullImage(const Image& image, bool full)
{
   std::scoped_lock lock(full_images.mutex);
   full_images.images.Set(GetHandle(image), full);
}

bool IsFullImage(const Image& image)
{
   std::scoped_lock lock(full_images.mutex);
   return full_images.images.Has(GetHandle(image));
}

// The game's call with overrides that a scaled frame can't do without
DrawResult DrawForScale(const Call& call, std::span<const Draw::Vulkan::BindingOverride> overrides, std::string_view pass)
{
   if (Draw::Vulkan::DrawOriginal(call, overrides))
      return DrawResult::Replaced;
   if (Settings::IsEnabled()) // Turned off in the middle of the frame it can't draw either
      RefuseScale(ScaleRefusal::Bindings, pass);
   return DrawResult::None;
}

// The game's call with a scale of 1 at `SCALE_ROW` of its view constants, whose image is Luma's of the output's size. KEEPS_INVERSE: zw stays the
// scene's, for the depth that the shader also reads. VIEW_SIZE_ROW: a second one with the scale, the drawn size / the image's.
template <size_t ROWS, size_t SCALE_ROW, size_t VIEW_SIZE_ROW = SCALE_ROW, bool KEEPS_INVERSE = false>
DrawResult DrawAtFullScale(const Call& call, std::string_view pass)
{
   std::array<Math::float4, ROWS> constants;
   if (!ReadConstants(call, 0, &constants))
   {
      RefuseScale(ScaleRefusal::Bindings, pass);
      return DrawResult::None;
   }
   Math::float4& scale = constants[SCALE_ROW];
   if (!Youngblood::IsScaled({scale.x, scale.y}))
      return DrawResult::None;
   scale = KEEPS_INVERSE ? Math::float4{1.f, 1.f, scale.z, scale.w} : Math::float4{1.f, 1.f, 1.f, 1.f};
   if constexpr (VIEW_SIZE_ROW != SCALE_ROW)
      constants[VIEW_SIZE_ROW] = {1.f, 1.f, 1.f, 1.f};
   const Draw::Vulkan::BindingOverride change = {.binding = 0, .constants = std::as_bytes(std::span(constants))};
   return DrawForScale(call, {&change, 1}, pass);
}

// ---- Ambient occlusion, in place of the game's SSDO ----

int32_t AmbientOcclusion = int32_t(Youngblood::AmbientOcclusion::XeGTAO);
#if DEVELOPMENT
Youngblood::AoTuning AoScale; // Of AO_TUNING
#else
constexpr Youngblood::AoTuning AoScale;
#endif

// For the overlay
struct
{
   std::atomic<AoFallback> fallback = AoFallback::None;
   std::atomic<bool> has_velocity = false;
   std::atomic<uint32_t> frames = 0;
   std::atomic<uint32_t> restarts = 0; // Of the history
} ambient_occlusion;

void SetAoFallback(AoFallback reason)
{
   static std::atomic<uint32_t> logged = 0;
   ambient_occlusion.fallback = reason;
   if (reason != AoFallback::None && IsFirst(&logged, reason))
      Log::Warning("Youngblood: Ambient Occlusion falls back because of: {}", Youngblood::AO_FALLBACK_NAMES[size_t(reason)]);
}

std::expected<AoRequest, AoFallback> FindAoRequest(const Call& call)
{
   const uint64_t frame_index = call.device_data->GetFrameInfo().timing.frame_index;
   if (frame_index < call.device_data->game->occlusion_retry_frame)
      return std::unexpected(AoFallback::Failed);
   if (!DB::HasShader(call.device, "Youngblood_AOInputs"_h) || !DB::HasShader(call.device, "Youngblood_AOApply"_h))
      return std::unexpected(AoFallback::Shaders);
   Youngblood::SsdoConstants constants;
   if (!ReadConstants(call, 0, &constants))
      return std::unexpected(AoFallback::Constants);
   const Image normals = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 1), specular = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 2);
   if (!normals || !specular || normals.samples != VK_SAMPLE_COUNT_1_BIT || specular.samples != VK_SAMPLE_COUNT_1_BIT || GetSize2D(normals) != GetSize2D(specular))
      return std::unexpected(AoFallback::Sources);
   const auto view = Youngblood::FindAoView(constants, GetSize2D(normals), AoScale);
   if (!view)
      return std::unexpected(view.error());
   auto& game = *call.device_data->game;
   const Image velocity = std::exchange(game.velocity, {});
   return AoRequest{.view = *view,
      .frame = {.inverse_view_matrix = constants.inverse_view_matrix,
         .ndc_to_view_mul = view->params.ndc_to_view_mul,
         .size = {view->params.width, view->params.height},
         .index = frame_index},
      .velocity_scale = {constants.resolution_scale.z, constants.resolution_scale.w},
      .normals = normals,
      .specular = specular,
      // The game may record a frame before the last one's present
      .velocity = frame_index - game.velocity_frame <= 1 ? velocity : Image()};
}

DrawResult KeepVelocity(const Call& call)
{
   auto& game = *call.device_data->game;
   game.velocity = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 1);
   game.velocity_frame = call.device_data->GetFrameInfo().timing.frame_index;
   return DrawResult::None;
}

// Luma's is drawn before the composite, which has the scene's depth: this pass only has it at half the size
DrawResult Ssdo(const Call& call)
{
   last_draws.occlusion = 0;
   auto& game = *call.device_data->game;
   std::expected<AoRequest, AoFallback> request = std::unexpected(AoFallback::None);
   if (AmbientOcclusion != int32_t(Youngblood::AmbientOcclusion::Vanilla))
      request = FindAoRequest(call);
   if (!request)
   {
      game.occlusion.reset();
      game.occlusion_history.Drop();
      SetAoFallback(request.error());
      return DrawResult::None;
   }
   game.occlusion = *request;
   return DrawResult::Replaced;
}

// The game's temporal filter, which it doesn't have with the TAA
DrawResult SsdoTaa(const Call& call)
{
   auto& occlusion = call.device_data->game->occlusion;
   if (!occlusion)
      return DrawResult::None;
   occlusion->velocity = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Pixel, 1, 1);
   return DrawResult::Replaced;
}

// At half the scene's size, accumulated over the frames, then as large as the game's targets. Null if a pass failed.
Image DrawAmbientOcclusion(const Call& call, AoRequest request, Image depth)
{
   const Math::uint2 full_size = GetSize2D(request.normals);
   const Image normals = FollowImage(call, request.normals, full_size), specular = FollowImage(call, request.specular, full_size), velocity = FollowImage(call, request.velocity, full_size);
   if (!depth || !normals || !specular || depth.samples != VK_SAMPLE_COUNT_1_BIT || GetSize2D(depth) != full_size)
      return {};
   depth.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   auto& [inputs, params] = request.view;
   auto& history = call.device_data->game->occlusion_history;
   const Youngblood::XeGTAO::Temporal temporal = history.Advance(request.frame);
   params.noise_index = history.GetNoiseIndex();
   if (velocity)
      inputs.velocity_scale = request.velocity_scale;

   const Math::uint2 size = {params.width, params.height};
   const auto half_depth = GetTexture(call.device, "youngblood_ao_depth"_h, size, VK_FORMAT_R32_SFLOAT);
   const auto half_normals = GetTexture(call.device, "youngblood_ao_normals"_h, size, VK_FORMAT_R8G8B8A8_SNORM);
   const auto motion = GetTexture(call.device, "youngblood_ao_motion"_h, size, VK_FORMAT_R16G16_SFLOAT);
   const auto occlusion = GetTexture(call.device, "youngblood_ao_occlusion"_h, size, VK_FORMAT_R16_SFLOAT);
   const auto visibility = GetTexture(call.device, "youngblood_ao"_h, full_size, VK_FORMAT_R16_SFLOAT);
   if (!half_depth || !half_normals || !motion || !occlusion || !visibility)
      return {};
   const std::span<const std::byte> constants = std::as_bytes(std::span(&inputs, 1));
   const std::array<Image, 3> from_game = {depth, normals, velocity};
   const std::array<Image, 5> results = {*occlusion, *half_depth, depth, normals, specular};
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_AOInputs"_h, .inputs = {.sources = from_game, .constants = constants}, .outputs = {*half_depth, *half_normals, *motion}, .groups = GetGroups(size)}) ||
      !Effects::XeGTAO::Vulkan::Draw(call.command_buffer, *half_depth, *occlusion, params, *half_normals, &temporal, *motion) ||
      !Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_AOApply"_h, .inputs = {.sources = results, .constants = constants}, .outputs = {*visibility}, .groups = GetGroups(inputs.scene_size)}))
      return {};
   ambient_occlusion.has_velocity = bool(velocity);
   ambient_occlusion.restarts += temporal.reset;
   return *visibility;
}

// The forward shaders' own is black, "AlbedoPatch.hpp" has them write it
DrawResult KeepAlbedo(const Call& call)
{
   auto& game = *call.device_data->game;
   game.albedo = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 3);
   game.albedo_frame = call.device_data->GetFrameInfo().timing.frame_index;
   game.albedo_thread = GetCurrentThreadId();
   return DrawResult::None;
}

struct CompositeConstants
{
   std::array<Math::float4, 24> view;
   Math::float4 instance;
};

constexpr size_t COMPOSITE_REFLECTIONS = 3; // Of the view's. The shader has no use for the x, "rt_textureLodBias": Luma's values say how it filters.
constexpr size_t COMPOSITE_SCALE = 7;

struct Guide
{
   uint64_t texture = 0;
   VkFormat format = VK_FORMAT_UNDEFINED;
   uint64_t tag = 0;
};

// In the order of the shader's outputs
constexpr std::array<Guide, 4> GUIDES = {{
   {.texture = "youngblood_diffuse_albedo"_h, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .tag = DB::Sr::DIFFUSE_ALBEDO},
   {.texture = "youngblood_specular_albedo"_h, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .tag = DB::Sr::SPECULAR_ALBEDO},
   {.texture = "youngblood_normals_roughness"_h, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .tag = DB::Sr::NORMALS_ROUGHNESS},
   {.texture = "youngblood_hit_distance"_h, .format = VK_FORMAT_R32_SFLOAT, .tag = DB::Sr::SPECULAR_HIT_DISTANCE},
}};

// Whether an upscaler will draw the frame whose composite reads `scale`: the game's TAA needs the game's blur of the reflections. A single frame of it, as
// at another scale's first one, doesn't end Ray Reconstruction: plain DLSS would have to be made for the next one.
bool ExpectsUpscaler(const Game::GameDeviceData& game, const Math::float4& scale)
{
   constexpr uint32_t MAX_FALLBACKS = 2;
   if (game.fallbacks >= MAX_FALLBACKS || (Youngblood::IsScaled({scale.x, scale.y}) && !Youngblood::IsLumaScale(scale)))
      return false;
   return scaling.can_upscale.load().value_or(last_draws.taa < RECENT_PRESENTS);
}

// Ray Reconstruction's guides, from what the composite reads. The scene's size in them, an x of 0 without them.
Math::uint2 DrawGuides(const Call& call, CompositeConstants* constants)
{
   auto& game = *call.device_data->game;
   const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
   const auto refuse = [frame](GuideRefusal reason, auto&& describe) {
      RefuseGuides(reason, [&] { return std::format("Composite of frame {} on thread {}, {}", frame, GetCurrentThreadId(), describe()); });
      return Math::uint2();
   };
   const Image last_albedo = std::exchange(game.albedo, {});
   const auto describe_albedo = [&game] { return std::format("albedo of frame {} from thread {}", game.albedo_frame, game.albedo_thread); };
   if (!last_albedo)
      return refuse(GuideRefusal::NoAlbedo, describe_albedo);
   // The game may record a frame before the last one's present
   if (frame - game.albedo_frame > 1)
      return refuse(GuideRefusal::OldAlbedo, describe_albedo);
   const bool has_view = ReadConstants(call, 0, &constants->view), has_instance = ReadConstants(call, 1, &constants->instance);
   if (!has_view || !has_instance)
      return refuse(GuideRefusal::Constants, [&] { return std::format("the view's: {}, the instance's: {}", has_view, has_instance); });
   const Math::float4& scale = constants->view[COMPOSITE_SCALE];
   if (!ExpectsUpscaler(game, scale))
      return refuse(GuideRefusal::NoUpscaler, [&] { return std::format("scale {} {}, {} fallbacks in a row, the last TAA {} presents ago, expected: {}", scale.x, scale.y, game.fallbacks.load(), last_draws.taa.load(), scaling.can_upscale.load().value_or(last_draws.taa < RECENT_PRESENTS)); });
   const auto find = [&call](uint32_t set, uint32_t binding) { return DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, set, binding); };
   Image depth = find(0, 3);
   const Math::uint2 full_size = GetSize2D(depth);
   depth.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   const std::array<Image, 5> sources = {depth, find(1, 3), find(1, 4), find(1, 5), FollowImage(call, last_albedo, full_size)};
   if (!std::ranges::all_of(sources, [&](const Image& image) { return image && image.samples == VK_SAMPLE_COUNT_1_BIT && GetSize2D(image) == full_size; }))
   {
      return refuse(GuideRefusal::Sources, [&] {
         std::string sizes = std::format("the albedo {}x{}, then depth, specular, normals, hit distance and the albedo as it is now:", GetSize2D(last_albedo).x, GetSize2D(last_albedo).y);
         for (const Image& image : sources)
            sizes += std::format(" {}x{}", image ? GetSize2D(image).x : 0, image ? GetSize2D(image).y : 0);
         return sizes;
      });
   }
   const Math::uint2 size = Youngblood::GetSceneSize(full_size, {scale.x, scale.y});
   Draw::Vulkan::ComputePass pass = {.shader = "Youngblood_RRGuides"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(constants, 1))}, .groups = GetGroups(size)};
   for (size_t i = 0; i < GUIDES.size(); i++)
   {
      const auto texture = GetTexture(call.device, GUIDES[i].texture, size, GUIDES[i].format);
      if (!texture)
         return refuse(GuideRefusal::Textures, [&] { return std::format("number {} of {}x{}", i, size.x, size.y); });
      pass.outputs[i] = *texture;
   }
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, pass))
      return refuse(GuideRefusal::Dispatch, [&] { return std::format("{}x{}", size.x, size.y); });
   return size;
}

// "DeferredComposite_*.hlsl" tells Luma's occlusion from the game's by its size, and leaves out the game's blur of the reflections for Ray Reconstruction
DrawResult DeferredComposite(const Call& call)
{
   last_draws.composite = 0;
   auto& game = *call.device_data->game;
   const auto request = std::exchange(game.occlusion, std::nullopt);
   std::array<Draw::Vulkan::BindingOverride, 2> changes;
   size_t count = 0;

   CompositeConstants constants;
   Math::uint2 guides_size;
   bool denoises = false;
   // How the blur isn't Luma's default one, 0: it is
   float blur = 0.f;
   if (call.hashes[size_t(ShaderStage::Compute)] == TRACED_COMPOSITE_CS)
   {
      last_draws.traced_composite = 0;
      last_draws.is_composite_traced = true;
      denoises = DenoisesReflections();
      if (denoises)
         guides_size = DrawGuides(call, &constants);
      const uint32_t blur_changes = (RTFilterSky != 0 ? CB::COMPOSITE_SKIP_SKY : 0) | (RTFilterSurface != 0 ? CB::COMPOSITE_SAME_SURFACE : 0);
      if (guides_size.x == 0 && (RTFilterFix == 0 || blur_changes != 0) && ReadConstants(call, 0, &constants.view))
         blur = RTFilterFix == 0 ? CB::COMPOSITE_GAME_BLUR : CB::COMPOSITE_CHANGES + float(blur_changes);
   }
   else if (last_draws.traced_composite >= RECENT_PRESENTS) // Another view of a frame with rays can be without them
   {
      last_draws.is_composite_traced = false;
   }
   if (guides_size.x != 0 || blur != 0.f)
   {
      constants.view[COMPOSITE_REFLECTIONS].x = guides_size.x != 0 ? CB::COMPOSITE_WITHOUT_BLUR : blur;
      changes[count++] = {.binding = 0, .constants = std::as_bytes(std::span(constants.view))};
   }
   const Image visibility = request ? DrawAmbientOcclusion(call, *request, DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 0, 3)) : Image();
   if (visibility)
      changes[count++] = {.binding = 1, .image = visibility, .set = 1};

   const bool drew = count > 0 && Draw::Vulkan::DrawOriginal(call, std::span(changes).first(count));
   if (denoises)
   {
      const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
      if (guides_size.x != 0)
      {
         if (drew)
            guided_frames++;
         else
            RefuseGuides(GuideRefusal::Composite, [&] { return std::format("Composite of frame {} on thread {}", frame, GetCurrentThreadId()); });
      }
      game.guides.Set({.size = drew ? guides_size : Math::uint2(), .frame = frame, .thread = GetCurrentThreadId()});
   }
   if (drew && visibility)
   {
      ambient_occlusion.frames++;
      SetAoFallback(AoFallback::None);
   }
   else if (request)
   {
      game.occlusion_history.Drop();
      game.occlusion_retry_frame = call.device_data->GetFrameInfo().timing.frame_index + Youngblood::AO_RETRY_FRAMES;
      SetAoFallback(AoFallback::Failed);
   }
   return drew ? DrawResult::Replaced : DrawResult::None;
}

// ---- SMAA, in place of the game's ----

int32_t SmaaEnable = 1; // 0 or 1

DrawResult KeepDepth(const Call& call)
{
   auto& game = *call.device_data->game;
   game.depth = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 0, 1);
   game.depth_frame = call.device_data->GetFrameInfo().timing.frame_index;
   return DrawResult::None;
}

// Raises SMAA's threshold away from the depth's edges. Null without a depth of this frame that fits.
Image DrawPredication(const Call& call, Math::uint2 size)
{
   auto& game = *call.device_data->game;
   Image depth = FollowImage(call, std::exchange(game.depth, {}), size);
   // The game may record a frame before the last one's present
   if (!depth || call.device_data->GetFrameInfo().timing.frame_index - game.depth_frame > 1)
      return {};
   depth.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   const auto edgeness = GetTexture(call.device, "youngblood_smaa_predication"_h, size, VK_FORMAT_R16_SFLOAT);
   if (!edgeness || !Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_SMAAPredication"_h, .inputs = {.sources = {&depth, 1}}, .outputs = {*edgeness}, .groups = GetGroups(size)}))
      return {};
   return *edgeness;
}

// Below the full resolution the rest of the image is an old one's
bool FillsImage(const Call& call, Math::uint2 size)
{
   const auto [dispatch, recorded] = Tracking::Vulkan::FindCommandBuffer(call.command_buffer);
   if (!recorded || recorded->state.viewports.empty() || recorded->state.scissors.empty())
      return false;
   const VkViewport& viewport = recorded->state.viewports[0];
   const VkRect2D& scissor = recorded->state.scissors[0];
   return uint32_t(viewport.width) == size.x && uint32_t(std::abs(viewport.height)) == size.y && scissor.extent.width >= size.x && scissor.extent.height >= size.y;
}

// Luma's is drawn in the blend's place, where the game has the target bound. The game keeps all of its own below the full resolution.
DrawResult SmaaEdges(const Call& call)
{
   auto& game = *call.device_data->game;
   const Image source = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Pixel, 0, 1);
   game.replaces_smaa = SmaaEnable != 0 && source && FillsImage(call, GetSize2D(source));
   return game.replaces_smaa ? DrawResult::Replaced : DrawResult::None;
}

DrawResult SmaaWeights(const Call& call)
{
   return call.device_data->game->replaces_smaa ? DrawResult::Replaced : DrawResult::None;
}

// FXAA's or the SMAA blend's target: the game draws the scene at its own scale into it, though it may have held one of the output's size
DrawResult MarkScaled(const Call& call)
{
   SetFullImage(DB::Vulkan::FindBoundTarget(call.command_buffer, 0), false);
   return DrawResult::None;
}

DrawResult SmaaBlend(const Call& call)
{
   MarkScaled(call);
   auto& game = *call.device_data->game;
   if (!std::exchange(game.replaces_smaa, false))
      return DrawResult::None;
   const Image source = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Pixel, 0, 3);
   const Image target = DB::Vulkan::FindBoundTarget(call.command_buffer, 0);
   if (!source || !target)
      return DrawResult::None;
   const Image predication = DrawPredication(call, GetSize2D(source));
   if (Effects::SMAA::Vulkan::Draw(call.command_buffer, source, target, {.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true}, {}, predication))
   {
      game.smaa_frames++;
      game.smaa_predicated += bool(predication);
      return DrawResult::Replaced;
   }
   // The game's edges and weights weren't drawn: its blend would read old ones
   return Draw::Vulkan::Copy(call.command_buffer, source, target) ? DrawResult::Replaced : DrawResult::None;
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
constexpr std::array<uint64_t, 2> REACTIVITY_TEXTURES = {"youngblood_reactivity_even"_h, "youngblood_reactivity_odd"_h};

Image FindLumaImage(VkDevice device, uint64_t name)
{
   const auto texture = DB::FindTexture(device, name);
   return texture ? Image(*texture) : Image();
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
void ShowDebugView(bool copies_depth, bool draws_mask)
{
   using Trace::DebugDraw::PassTarget;
   using Trace::DebugDraw::ViewMode;
   std::optional<PassTarget> target;
   if (MvDebugView == Trace::DebugDraw::MV_VIEW_MOTION_VECTORS)
      target = PassTarget{.luma_pass = copies_depth ? "Youngblood_SRScaled" : "Youngblood_SRInputs", .mode = ViewMode::UnorderedAccess, .slot = 1};
   else if (MvDebugView == MV_VIEW_REACTIVE && draws_mask)
      target = PassTarget{.luma_pass = "Youngblood_SRMask", .mode = ViewMode::UnorderedAccess, .slot = 0};
   Trace::DebugDraw::ShowMvView(MvDebugView, target);
}
#endif

struct TaaImages
{
   Image depth;
   Image water; // Tiny without water
   Image opaque;
   Image velocity;
   Image scene;
   Image target;
   Image motion_blur; // The second target
};

std::optional<TaaImages> FindTaaImages(const Call& call, const Math::float4& tex_size)
{
   const auto find = [&call](uint32_t set, uint32_t binding) { return DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, set, binding); };
   TaaImages images = {.depth = find(0, 1), .water = find(0, 2), .opaque = find(0, 3), .velocity = find(1, 1), .scene = find(1, 3), .target = find(1, 5), .motion_blur = find(1, 6)};
   for (const Image* image : {&images.depth, &images.opaque, &images.velocity, &images.scene, &images.target, &images.motion_blur})
   {
      const Math::uint2 size = *image ? GetSize2D(*image) : Math::uint2();
      if (!*image || image->samples != VK_SAMPLE_COUNT_1_BIT || float(size.x) != tex_size.x || float(size.y) != tex_size.y)
         return std::nullopt;
   }
   images.depth.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   if (images.water.format == images.depth.format)
      images.water.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   return images;
}

// None yet, or a loading screen or a video in between: they have no TAA
bool IsHistoryLost(uint64_t last_frame, uint64_t frame)
{
   return last_frame == 0 || frame - last_frame > Youngblood::MAX_FRAME_GAP;
}

// The scene from before the depth of field. Null without one of at least `size`, as in the first frame of another render scale.
Image FindSceneCopy(const Call& call, Math::uint2 size)
{
   const Math::uint2 copied = call.device_data->game->scene_copy_size;
   return copied.x != 0 && copied.x >= size.x && copied.y >= size.y ? FindLumaImage(call.device, "youngblood_scene_copy"_h) : Image();
}

// FSR's, XeSS's and Luma TAA's reactive mask, of a scene of `size`. Null if it couldn't be drawn.
Image DrawReactiveMask(const Call& call, const TaaImages& images, Youngblood::TaaInputs constants, const Image& exposure, const Image& motion_vectors, Math::uint2 size, VkImage depth_of_field_scene)
{
   auto& game = *call.device_data->game;
   const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
   const Math::uint2 texture_size = GetSize2D(motion_vectors);
   const uint32_t index = game.reactivity_index ^ 1;
   const auto mask = GetTexture(call.device, "youngblood_reactive"_h, texture_size, VK_FORMAT_R8_UNORM);
   const auto reactivity = GetTexture(call.device, REACTIVITY_TEXTURES[index], texture_size, VK_FORMAT_R8_UNORM);
   const auto previous = GetTexture(call.device, REACTIVITY_TEXTURES[index ^ 1], texture_size, VK_FORMAT_R8_UNORM);
   if (!mask || !reactivity || !previous)
      return {};
   constants.has_reactivity = !IsHistoryLost(game.reactivity_frame, frame) && !previous->created ? 1.f : 0.f;
   constants.previous_scene_size = {float(game.reactivity_size.x), float(game.reactivity_size.y)};
   std::array<Image, 8> sources = {images.depth, images.velocity, images.scene, images.opaque, exposure, *previous, motion_vectors, images.water};
   if (depth_of_field_scene == images.scene.image)
   {
      // The blur isn't a transparent. Without the copy nothing is one, as the upscalers restart when the mask comes and goes.
      const Image copy = FindSceneCopy(call, size);
      sources[2] = copy ? copy : images.opaque;
   }
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_SRMask"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {*mask, *reactivity}, .groups = GetGroups(size)}))
      return {};
   game.reactivity_index = index;
   game.reactivity_size = size;
   game.reactivity_frame = frame;
   return *mask;
}

// Below 100%: what the rest of the frame reads of the upscaler's `output`, all of the output's size, in textures of Luma's, and at the scene's size
// in the game's own target what the next frame's reflections read
bool DrawUpscaled(const Call& call, const TaaImages& images, const Youngblood::TaaInputs& constants, const Image& output, Math::uint2 render_size)
{
   const Math::uint2 size = GetSize2D(images.target), tiles = Youngblood::GetTileMapSize(size);
   const auto velocity_tiles = GetTexture(call.device, "youngblood_velocity_tiles"_h, tiles, VK_FORMAT_R16G16_SFLOAT);
   if (!velocity_tiles)
      return false;
   const std::array<Image, 2> sources = {images.depth, images.velocity};
   const Draw::Vulkan::Inputs vectors = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true};
   const Math::float4 scene_size = {float(render_size.x), float(render_size.y)};
   const Draw::Vulkan::Inputs from_upscaled = {.sources = {&output, 1}, .constants = std::as_bytes(std::span(&scene_size, 1)), .linear_first = true};
   return Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_SRTiles"_h, .inputs = vectors, .outputs = {*velocity_tiles}, .groups = {tiles.x, tiles.y, 1}}) &&
      Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_SRBlur"_h, .inputs = vectors, .outputs = {images.motion_blur}, .groups = GetGroups(size)}) &&
      Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_SRSanitize"_h, .outputs = {output}, .groups = GetGroups(size)}) &&
      Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_SRHistory"_h, .inputs = from_upscaled, .outputs = {images.target}, .groups = GetGroups(render_size)});
}

// What the upscalers and frame generation both read
struct SceneInputs
{
   TaaImages images;
   Youngblood::TaaInputs constants;
   Image motion_vectors;
   Math::uint2 render_size; // The part of the images that the scene fills
   bool for_generation = false; // With the depth's copy that frame generation reads
};

#if DEVELOPMENT
enum class MatrixOrder : int32_t
{
   Default,
   FlippedY, // Of the clip space
   Transposed,
   Count,
};

constexpr std::array<std::string_view, size_t(MatrixOrder::Count)> MATRIX_LABELS = {"Default", "Clip Y flipped", "Transposed"};

void ChangeMatrices(Camera* camera)
{
   constexpr size_t SIZE = 4;
   for (size_t row = 0; row < SIZE; row++)
   {
      if (MatrixOrder(RRMatrices) == MatrixOrder::FlippedY)
         camera->view_to_clip[row * SIZE + 1] *= -1.f;
      for (size_t column = row + 1; column < SIZE && MatrixOrder(RRMatrices) == MatrixOrder::Transposed; column++)
      {
         for (float* const matrix : {camera->world_to_view, camera->view_to_clip})
            std::swap(matrix[row * SIZE + column], matrix[column * SIZE + row]);
      }
   }
}
#endif

// The motion vectors, and the tags of them, the depth and the camera. At 100% before an upscaler also the TAA's second target, which the motion
// blur reads: below 100% "DrawUpscaled" draws it, without an upscaler the game's TAA.
std::expected<SceneInputs, SrFallback> DrawSceneInputs(const Call& call, bool upscales, bool generates)
{
   auto& game = *call.device_data->game;
   const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
   Youngblood::TaaInputs constants = {.reactive_scale = ReactiveScale, .reactive_threshold = ReactiveThreshold, .reactive_change = ReactiveChange};
   if (!ReadConstants(call, 0, &constants.view) || !ReadConstants(call, 1, &constants.instance))
      return std::unexpected(SrFallback::Inputs);
   scaling.output_size = Math::uint2{uint32_t(constants.instance.tex_size.x), uint32_t(constants.instance.tex_size.y)};
   const Math::float2 fraction = {constants.view.resolution_scale.x, constants.view.resolution_scale.y};
   const bool scaled = Youngblood::IsScaled(fraction);
   if (scaled && (!upscales || !Youngblood::IsLumaScale(constants.view.resolution_scale)))
      return std::unexpected(SrFallback::ResolutionScale);
   if (scaled && !Youngblood::post_process.can_upscale)
      return std::unexpected(SrFallback::Asynchronous);
   if (constants.view.renderer_parms.x == 1.f) // Its velocity has other rules
      return std::unexpected(SrFallback::DeferredRendering);
   const std::optional<uint32_t> phase = Youngblood::FindJitterPhase(constants.view, Youngblood::post_process.phase);
   game.jitter_phase = phase ? int32_t(*phase) : -1;
   if (!phase && !generates) // Frame generation doesn't need it
      return std::unexpected(SrFallback::NoJitter);
   const std::optional<Youngblood::Projection> projection = Youngblood::FindProjection(constants.view);
   const std::optional<TaaImages> images = FindTaaImages(call, constants.instance.tex_size);
   if (!projection || !images)
      return std::unexpected(SrFallback::Inputs);
   constants.previous_origin = Youngblood::GetPreviousOrigin(constants.view);

   const Math::uint2 output_size = GetSize2D(images->target);
   const Math::uint2 size = scaled ? Youngblood::GetSceneSize(output_size, fraction) : output_size;
   scaling.render_size = size;
   // One feature for all of an adaptive scale's sizes. The first frames after a change of the setting can still have another one.
   const Math::float2 min_fraction = GetEngineScale().min_fraction;
   const Math::uint2 min_size = Youngblood::GetSceneSize(output_size, min_fraction);
   const bool adaptive = min_fraction.x > 0.f && size.x >= min_size.x && size.y >= min_size.y;
   // Large enough for all of an adaptive scale's sizes too, with the scene in their corner: new ones would lose the history
   const Math::uint2 texture_size = adaptive ? output_size : size;
   const auto motion_vectors = GetTexture(call.device, "youngblood_motion_vectors"_h, texture_size, VK_FORMAT_R16G16_SFLOAT);
   // Frame generation reads the depth at the present, only from a texture of Luma's. Below 100% the upscalers read it too: of the game's they could
   // reach what is next to the scene.
   const bool copies_depth = scaled || !upscales; // In the pass of the motion vectors
   const auto depth_copy = copies_depth || generates ? GetTexture(call.device, "youngblood_depth"_h, texture_size, VK_FORMAT_R32_SFLOAT) : std::nullopt;
   if (!motion_vectors || (copies_depth && !depth_copy))
      return std::unexpected(SrFallback::Failed);
   if (motion_vectors->created)
      game.upscaled_frame = game.generation_frame = 0; // Of another size: both start over, the upscaler in a later frame if not in this one

   const Camera without_matrices = {.vert_fov = projection->vertical_fov, .near_plane = projection->near_plane, .far_plane = projection->far_plane};
   Camera camera = Youngblood::FindCamera(constants).value_or(without_matrices);
   camera.jitter_pixels = phase ? Youngblood::GetJitter(*phase) : Math::float2();
#if DEVELOPMENT
   ChangeMatrices(&camera);
#endif
   // For frame generation alone, after a pause too: the upscaler has its own reset
   camera.camera_cut = generates && IsHistoryLost(game.generation_frame, frame);
   call.device_data->SetRenderRange(adaptive ? std::optional(RenderSizeRange{min_size, output_size}) : std::nullopt);
   call.device_data->SetRenderResolution(size, &camera);
#if DEVELOPMENT
   FindTurn(camera);
   ShowDebugView(copies_depth, upscales && DrawsMask(call.device));
#endif
   const std::array<Image, 2> sources = {images->depth, images->velocity};
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = copies_depth ? "Youngblood_SRScaled"_h : "Youngblood_SRInputs"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {copies_depth ? Image(*depth_copy) : images->motion_blur, *motion_vectors}, .groups = GetGroups(size)}))
      return std::unexpected(SrFallback::Failed);
   const bool has_copy = depth_copy && (copies_depth || Draw::Vulkan::DispatchCompute(call.command_buffer, {.name = "Luma Copy", .shader = "Copy_CS"_h, .inputs = {.sources = {&images->depth, 1}}, .outputs = {*depth_copy}, .groups = GetGroups(size)}));
   DB::TagResource(call.command_buffer, DB::Scene::DEPTH, has_copy ? Image(*depth_copy) : images->depth);
   DB::TagResource(call.command_buffer, DB::Scene::MOTION_VECTORS, *motion_vectors);
   return SceneInputs{.images = *images,
      .constants = constants,
      .motion_vectors = *motion_vectors,
      .render_size = size,
      .for_generation = generates && has_copy};
}

// Ray Reconstruction's guide of the depth of field, from `scene` before anything else is drawn into it. Once per frame. `size`: of the part that
// the scene fills.
void DrawBlurGuide(const Call& call, const Image& scene, Math::uint2 size)
{
   auto& game = *call.device_data->game;
   const Image sharp = FindSceneCopy(call, size);
   if (game.has_blur_guide || RRBlurGuide == 0 || !sharp)
      return;
   const auto guide = GetTexture(call.device, "youngblood_blur_guide"_h, GetSize2D(sharp), VK_FORMAT_R16_SFLOAT);
   const std::array<Image, 2> sources = {scene, sharp};
   game.has_blur_guide = guide && Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_RRBlur"_h, .inputs = {.sources = sources}, .outputs = {*guide}, .groups = GetGroups(size)});
}

// Ray Reconstruction's color before the transparents, in the scene's format. Null if it couldn't be drawn.
Image DrawOpaqueColor(const Call& call, const TaaImages& images, Math::uint2 size)
{
   if (images.opaque.format != images.scene.format)
      return {};
   const auto color = GetTexture(call.device, "youngblood_opaque_color"_h, size, images.scene.format);
   const std::array<Image, 3> sources = {images.depth, images.opaque, images.scene};
   const bool drew = color && Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_RROpaque"_h, .inputs = {.sources = sources}, .outputs = {*color}, .groups = GetGroups(size)});
   return drew ? Image(*color) : Image();
}

SrFallback DrawSuperResolution(const Call& call, const SceneInputs& scene, VkImage depth_of_field_scene)
{
   auto& game = *call.device_data->game;
   const VkCommandBuffer commands = call.command_buffer;
   const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
   const TaaImages& images = scene.images;
   if (game.jitter_phase < 0)
      return SrFallback::NoJitter;
   // Never an upscaler with its own auto exposure. Ray Reconstruction reads none: it draws the first frame after a loading screen too.
   const Image exposure = FindLumaImage(call.device, "youngblood_exposure"_h);
   const Youngblood::DrawnGuides guides = game.guides.Get();
   const bool denoises = DenoisesReflections();
   GuideRefusal refusal = Youngblood::FindGuideRefusal(guides, frame, scene.render_size);
   if (refusal == GuideRefusal::None && !denoises)
      refusal = GuideRefusal::Inactive;
   const bool is_guided = refusal == GuideRefusal::None;
   if (is_guided)
      guide_refusals.early_taas += guides.frame != frame;
   else if (denoises || refusal == GuideRefusal::Inactive)
      RefuseGuides(refusal, [&] { return std::format("TAA of frame {} on thread {}, scene {}x{}, last composite: frame {} on thread {}, guides {}x{}", frame, GetCurrentThreadId(), scene.render_size.x, scene.render_size.y, guides.frame, guides.thread, guides.size.x, guides.size.y); });
   if (!is_guided && (!exposure || IsHistoryLost(game.exposure_frame, frame)))
      return SrFallback::Exposure;
   const Math::uint2 output_size = GetSize2D(images.target);
   // The same one in every frame: the game alternates its TAA targets (DLSS Best Practices OUT-4)
   const auto output = GetTexture(call.device, "youngblood_output"_h, output_size, VK_FORMAT_R16G16B16A16_SFLOAT);
   if (!output)
      return SrFallback::Failed;

   const Image mask = exposure && DrawsMask(call.device) ? DrawReactiveMask(call, images, scene.constants, exposure, scene.motion_vectors, scene.render_size, depth_of_field_scene) : Image();
   if (UsesMask(call.device))
   {
      if (!mask)
         return SrFallback::Failed;
      DB::TagResource(commands, DB::Sr::REACTIVE, mask);
   }
   DB::TagResource(commands, DB::Sr::COLOR, images.scene);
   DB::TagResource(commands, DB::Sr::EXPOSURE, exposure);
   DB::TagResource(commands, DB::Sr::OUTPUT, *output);
   if (is_guided)
   {
      for (const Guide& guide : GUIDES)
         DB::TagResource(commands, guide.tag, FindLumaImage(call.device, guide.texture));
      if (depth_of_field_scene == images.scene.image)
         DrawBlurGuide(call, images.scene, scene.render_size);
      // Null without one. The last frame with a depth of field may have had one.
      DB::TagResource(commands, DB::Sr::DEPTH_OF_FIELD, game.has_blur_guide && depth_of_field_scene != VK_NULL_HANDLE ? FindLumaImage(call.device, "youngblood_blur_guide"_h) : Image());
      DB::TagResource(commands, DB::Sr::COLOR_BEFORE_TRANSPARENCY, RROpaqueColor != 0 ? DrawOpaqueColor(call, images, scene.render_size) : Image());
   }
   const bool reset = IsHistoryLost(game.upscaled_frame, frame);
   if (!SR::Draw(commands, {.output_size = output_size, .render_size = scene.render_size, .reset = reset, .ignores_alpha = true})) // "output_cs" and "sanitize_cs" write 1
      return SrFallback::Failed;
   const Image upscaled = *output;
   const Math::float4& scale = scene.constants.view.resolution_scale;
   if (const Math::float2 fraction = {scale.x, scale.y}; Youngblood::IsScaled(fraction))
   {
      if (!DrawUpscaled(call, images, scene.constants, upscaled, scene.render_size))
         return SrFallback::Failed;
      game.accumulation = images.target.image;
      game.upscaled_fraction = fraction;
      Youngblood::post_process.upscaled = true;
   }
   else if (!Draw::Vulkan::DispatchCompute(commands, {.shader = "Youngblood_SROutput"_h, .inputs = {.sources = {&upscaled, 1}}, .outputs = {images.target}, .groups = GetGroups(output_size)}))
   {
      return SrFallback::Failed;
   }
   game.upscaled_frame = frame;
   sr_frames.upscaled++;
   sr_frames.resets += reset;
   return SrFallback::None;
}

// Whatever is missing, the game's TAA draws, and writes its second target again
DrawResult Taa(const Call& call)
{
   auto& game = *call.device_data->game;
   last_draws.taa = 0;
   call.device_data->MarkPass(PassMarker::Taa);
   KeepDepth(call);
   const VkImage depth_of_field_scene = std::exchange(game.depth_of_field_scene, VK_NULL_HANDLE);
   game.jitter_phase = -1;
   game.sr_fallback = SrFallback::None;
   game.generates = frame_generation.has_inputs = false;
   const bool upscales = SR::IsActive(), can_generate = CanGenerate();
   const bool generates = can_generate && !Youngblood::IsPaused(pause_location);
   if (!upscales && !generates)
      return DrawResult::None;
   const std::expected<SceneInputs, SrFallback> scene = DrawSceneInputs(call, upscales, generates);
   SrFallback fallback = SrFallback::None;
   if (!scene)
      fallback = scene.error();
   else if (upscales)
      fallback = DrawSuperResolution(call, *scene, depth_of_field_scene);
   game.sr_fallback = fallback;
   game.fallbacks = fallback == SrFallback::None ? 0 : game.fallbacks + 1;
   if (scene && scene->for_generation)
   {
      game.generates = frame_generation.has_inputs = true;
      game.generation_frame = call.device_data->GetFrameInfo().timing.frame_index;
   }
   else if (scene && can_generate)
   {
      // Core generates from Luma's own images alone: with the game's the frame has none, and the next one that has starts over
      DB::TagResource(call.command_buffer, DB::Scene::DEPTH, scene->images.depth);
      DB::TagResource(call.command_buffer, DB::Scene::MOTION_VECTORS, scene->images.velocity);
   }
   static std::atomic<uint32_t> logged = 0, logged_generation = 0;
   if (generates && !scene && IsFirst(&logged_generation, fallback))
      Log::Warning("Youngblood: no frames are generated because of: {}", Youngblood::SR_FALLBACK_NAMES[size_t(fallback)]);
   if (!upscales)
      return DrawResult::None;
   sr_frames.fallback += fallback != SrFallback::None;
   if (fallback != SrFallback::None && IsFirst(&logged, fallback))
      Log::Warning("Youngblood: the game's TAA draws in place of the upscaler because of: {}", Youngblood::SR_FALLBACK_NAMES[size_t(fallback)]);
   return fallback == SrFallback::None ? DrawResult::Replaced : DrawResult::None;
}

// Its foam where the water meets the scene reads the scene's depth as if it filled the image. The shader has no scale, but only uses these two rows of the
// view projection for that: they move the scene's corner of the image to where it reads.
DrawResult WaterVertices(const Call& call)
{
   if (!scaling.engine)
      return DrawResult::None;
   const Math::float2 scale = {scaling.engine->scale[0], scaling.engine->scale[1]};
   if (!Youngblood::IsScaled(scale))
      return DrawResult::None;
   std::array<Math::float4, 18> constants;
   if (!ReadConstants(call, 0, &constants))
      return DrawResult::None;
   Youngblood::ScaleProjection(&constants[7], &constants[8], constants[10], scale);
   const Draw::Vulkan::BindingOverride change = {.binding = 0, .constants = std::as_bytes(std::span(constants))};
   return Draw::Vulkan::DrawOriginal(call, {&change, 1}) ? DrawResult::Replaced : DrawResult::None;
}

// The TAA will have them
bool HasGuides(const Call& call)
{
   return DenoisesReflections() && Youngblood::FindGuideRefusal(call.device_data->game->guides.Get(), call.device_data->GetFrameInfo().timing.frame_index) == GuideRefusal::None;
}

// It blurs the scene that the TAA reads next: keeps what the reactive mask and Ray Reconstruction's guide compare from before it
DrawResult DepthOfField(const Call& call)
{
   auto& game = *call.device_data->game;
   game.has_blur_guide = game.has_outlines = false;
   game.scene_copy_size = {};
   if (!SR::IsActive() || (!DrawsMask(call.device) && !HasGuides(call)))
      return DrawResult::None;
   const Image scene = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Pixel, 1, 1);
   game.depth_of_field_scene = scene.image;
   if (!scene)
      return DrawResult::None;
   // Only the part that the scene fills, by the last TAA. An adaptive scale changes it all the time: all of the image then.
   const Math::uint2 full_size = GetSize2D(scene), last_size = scaling.render_size;
   const bool is_part = GetEngineScale().min_fraction.x <= 0.f && last_size.x != 0 && last_size.x < full_size.x && last_size.y < full_size.y;
   const Math::uint2 size = is_part ? last_size : full_size;
   const auto copy = GetTexture(call.device, "youngblood_scene_copy"_h, size, scene.format);
   if (copy && (is_part ? Draw::Vulkan::DispatchCompute(call.command_buffer, {.name = "Luma Copy", .shader = "Copy_CS"_h, .inputs = {.sources = {&scene, 1}}, .outputs = {*copy}, .groups = GetGroups(size)}) : Draw::Vulkan::Copy(call.command_buffer, scene, *copy)))
      game.scene_copy_size = size;
   return DrawResult::None;
}

// Before the game draws them: Ray Reconstruction's blur guide first, which has to be without them. Then they go into the copy from before the depth
// of field too, or the mask would take them for something new.
void AddOutlines(const Call& call)
{
   auto& game = *call.device_data->game;
   const Image scene = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 3);
   if (!scene || scene.image != game.depth_of_field_scene || game.has_outlines)
      return;
   constexpr size_t RESOLUTION_SCALE = 1, MANUAL_EXPOSURE = 2;
   std::array<Math::float4, MANUAL_EXPOSURE + 1> constants;
   const bool has_constants = ReadConstants(call, 0, &constants);
   const Math::uint2 full_size = GetSize2D(scene);
   const Math::uint2 size = has_constants ? Youngblood::GetSceneSize(full_size, {constants[RESOLUTION_SCALE].x, constants[RESOLUTION_SCALE].y}) : full_size;
   if (HasGuides(call))
      DrawBlurGuide(call, scene, size);

   struct
   {
      Math::float4 manual_exposure;
      Math::float4 scene_pixel;
   } inputs;

   if (!has_constants || !DrawsMask(call.device) || !ReadConstants(call, 1, &inputs.scene_pixel))
      return;
   inputs.manual_exposure = constants[MANUAL_EXPOSURE];
   const Image copy = FindSceneCopy(call, size);
   const Image outlines = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 2), exposure = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 1);
   if (!copy || !outlines || !exposure)
      return;
   const std::array<Image, 2> sources = {outlines, exposure};
   game.has_outlines = Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_SROutlines"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&inputs, 1)), .linear_first = true}, .outputs = {copy}, .groups = GetGroups(size)});
}

DrawResult PreTaaComposite(const Call& call)
{
   if (SR::IsActive())
      AddOutlines(call);
   return DrawResult::None;
}

// Below 100% the shader divides its UV by the scale twice, once with the first row (the drawn size / the image's, and the inverse)
DrawResult PreTaaGlows(const Call& call)
{
   PreTaaComposite(call);
   std::array<Math::float4, 18> constants; // The second one is the scale
   if (!ReadConstants(call, 0, &constants) || !Youngblood::IsScaled({constants[1].x, constants[1].y}))
      return DrawResult::None;
   constants[0] = {1.f, 1.f, 1.f, 1.f};
   const Draw::Vulkan::BindingOverride change = {.binding = 0, .constants = std::as_bytes(std::span(constants))};
   return Draw::Vulkan::DrawOriginal(call, {&change, 1}) ? DrawResult::Replaced : DrawResult::None;
}

// Below 100% its first pass reads what the TAA wrote, and each reads the map of the largest vectors: Luma's, of the output's size
DrawResult MotionBlur(const Call& call)
{
   if (!Youngblood::post_process.upscaled)
      return DrawResult::None;
   const Image image = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 1);
   const Image upscaled = FindLumaImage(call.device, "youngblood_output"_h), velocity_tiles = FindLumaImage(call.device, "youngblood_velocity_tiles"_h);

   struct
   {
      Math::float4 position_to_view_texture;
      Math::float4 last_position; // Half a pixel before the scene's edges
   } constants;

   if (!upscaled || !velocity_tiles) // As in the frame of a resize
      return DrawResult::None;
   if (!image || !ReadConstants(call, 0, &constants))
   {
      RefuseScale(ScaleRefusal::Bindings, "the motion blur");
      return DrawResult::None;
   }
   const Math::float2 fraction = call.device_data->game->upscaled_fraction;
   constants.last_position.x += 1.f - fraction.x;
   constants.last_position.y += 1.f - fraction.y;
   const std::array<Draw::Vulkan::BindingOverride, 3> overrides = {{{.binding = 0, .constants = std::as_bytes(std::span(&constants, 1))}, {.binding = 1, .image = velocity_tiles}, {.binding = 1, .image = upscaled, .set = 1}}};
   const bool is_first = image.image == call.device_data->game->accumulation;
   return DrawForScale(call, std::span(overrides).first(is_first ? 3 : 2), "the motion blur");
}

// The exposure of the scene the upscaler reads next frame: at the TAA the game's own is still this one too
void KeepExposure(const Call& call)
{
   constexpr size_t TONEMAP_PARMS = 15;
   std::array<Math::float4, TONEMAP_PARMS + 1> constants;
   const Image auto_exposure = DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 0, 1);
   const auto exposure = GetTexture(call.device, "youngblood_exposure"_h, {1, 1}, VK_FORMAT_R32_SFLOAT);
   if (!auto_exposure || !exposure || !ReadConstants(call, 0, &constants))
      return;
   if (Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_SRExposure"_h, .inputs = {.sources = {&auto_exposure, 1}, .constants = std::as_bytes(std::span(&constants[TONEMAP_PARMS], 1))}, .outputs = {*exposure}}))
      call.device_data->game->exposure_frame = call.device_data->GetFrameInfo().timing.frame_index;
}

DrawResult Tonemap(const Call& call)
{
   last_draws.tonemap = 0;
   if (SR::IsActive())
      KeepExposure(call);
   const bool upscaled = std::exchange(Youngblood::post_process.upscaled, false);
   SetFullImage(DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 4), upscaled);
   return upscaled ? DrawAtFullScale<27, 1, 3>(call, "the tonemap") : DrawResult::None;
}

// The final pass a second time without the UI, for frame generation: Core brings it to the display as the game's image
void DrawHudless(const Call& call, const Image& canvas, bool is_full)
{
   struct
   {
      std::array<Math::float4, 5> view; // The scale first
      std::array<Math::float4, 5> instance; // The last one has integers
   } constants;

   const Image target = call.dispatch ? DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Compute, 1, 3) : DB::Vulkan::FindBoundTarget(call.command_buffer, 0);
   if (!canvas || !target || !ReadConstants(call, 0, &constants.view) || !ReadConstants(call, 1, &constants.instance))
      return;
   if (is_full)
      constants.view[0] = {1.f, 1.f, 1.f, 1.f}; // As DrawAtFullScale
   const Math::uint2 size = GetSize2D(target);
   // In the target's format, whose steps the dither is for
   const auto hudless = GetTexture(call.device, DB::Fg::HUDLESS, size, target.format);
   if (!hudless || !Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "Youngblood_Hudless"_h, .inputs = {.sources = {&canvas, 1}, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true}, .outputs = {*hudless}, .groups = GetGroups(size)}))
      return;
   DB::TagResource(call.command_buffer, DB::Fg::HUDLESS);
   frame_generation.hudless_frames++;
}

DrawResult Final(const Call& call)
{
   const Image canvas = DB::Vulkan::FindBoundImage(call.command_buffer, GetStage(call), 1, 1);
   const bool is_full = IsFullImage(canvas);
   // Not of a fullscreen video, which has no TAA
   if (call.device_data->game->generates.exchange(false) && Resources::LumaCBuffers::cb_luma_global_settings.GameSettings.IsVideo == 0.f)
      DrawHudless(call, canvas, is_full);
   return is_full ? DrawAtFullScale<5, 0>(call, "the final pass") : DrawResult::None;
}

template <uint32_t IMAGE_BINDING>
DrawResult LastImageUI(const Call& call)
{
   return IsFullImage(DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Pixel, 1, IMAGE_BINDING)) ? DrawAtFullScale<6, 5>(call, "the UI's blur") : DrawResult::None;
}

DrawResult DepthCulledUI(const Call& call)
{
   return IsFullImage(DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Pixel, 1, 1)) ? DrawAtFullScale<7, 4, 4, true>(call, "the UI over near things") : DrawResult::None;
}

// A fullscreen video is drawn into the UI's target and nothing is tonemapped. The final pass can't tell it from the UI by itself.
void OnPresent(DeviceData& device_data, IDXGISwapChain*)
{
   scaling.upscaler = SR::GetActiveType(std::get<VkDevice>(device_data.device));
   Resources::Samplers::SetLodBias(device_data.device, GetEngineScale().mip_bias);
   // No TAA tells the scene's size then
   if (!SR::IsActive() || last_draws.taa >= RECENT_PRESENTS)
      device_data.SetRenderResolution(device_data.GetResolutions().output);
   const bool is_video = last_draws.video < RECENT_PRESENTS && last_draws.tonemap >= RECENT_PRESENTS;
   Resources::LumaCBuffers::cb_luma_global_settings.GameSettings.IsVideo = is_video ? 1.f : 0.f;
   for (std::atomic<uint32_t>* const last : {&last_draws.tonemap, &last_draws.taa, &last_draws.video, &last_draws.shading_rate, &last_draws.occlusion, &last_draws.composite, &last_draws.traced_composite, &last_draws.native_dlss})
   {
      if (*last < UINT32_MAX / 2)
         ++*last;
   }
#if DEVELOPMENT
   if (first_turn.is_next.exchange(false))
      first_turn.present_ms = Effects::LowLatency::GetTimeMs();
   if (!Trace::DebugDraw::ShowMvView(MvDebugView))
      Settings::Set("mv_debug_view", Trace::DebugDraw::MV_VIEW_OFF);
#endif
}

// Before the engine's first frame. Without it there is no Render Scale, and no frame generation if the game's post process is asynchronous.
void InstallEngine()
{
   const std::expected<Youngblood::Engine, std::string_view> engine = Youngblood::FindEngine();
   if (!engine)
      return RefuseEngine(ScaleRefusal::Engine, engine.error());
   scaling.engine = *engine;
   if (!Youngblood::Install(*engine, OnEngineFrame))
      return RefuseEngine(ScaleRefusal::Engine, "it can't be patched");
   const std::optional<Youngblood::ShadingRate> shading_rate = Youngblood::FindShadingRate();
   if (!shading_rate || !Youngblood::InstallShadingRate(*shading_rate))
      Log::Warning("Youngblood: the engine's shading rate wasn't found in this build, saving the video settings with Render Scale on turns NVIDIA Adaptive Shading off");
   const std::optional<Youngblood::Detail> detail = Youngblood::FindDetail();
   if (!detail || !Youngblood::InstallDetail(*detail))
      Log::Warning("Youngblood: the engine's water wasn't found in this build, it loses detail with Render Scale");
}

void OnInitDevice(DeviceData& device_data)
{
   Resources::Samplers::SetLodBias(device_data.device, 0.f); // Core's own would be the upscalers', whatever the game draws
   // Core makes the device for a provider only with it on by then. Later it can be turned off and on again until the game restarts.
   if (FG::IsSelected())
      frame_generation.can_run = true;
   // The game sets its flag again for each device
   static std::byte* const native_dlss = Youngblood::FindNativeDlss();
   if (native_dlss)
      Youngblood::TurnOffNativeDlss(native_dlss);
   static std::once_flag installed;
   std::call_once(installed, [] {
      if (!native_dlss)
         Log::Warning("Youngblood: the game's own DLSS wasn't found in this build, it has to be off in the game's video settings");
      pause_location = Youngblood::FindPause();
      if (!pause_location.game)
         Log::Warning("Youngblood: the game's pause wasn't found in this build, frames are generated in the pause menu too");
      InstallEngine();
      std::byte* const frame_start = Youngblood::FindFrameStart();
      if (!frame_start || !Youngblood::InstallFrameStart(frame_start, OnFrameStart))
         Log::Warning("Youngblood: the start of the game's frame wasn't found in this build, Low Latency and the frame rate limits wait after the input is read");
   });
}

void DrawSettings(DeviceData& device_data)
{
   const auto warn = [](std::string_view text) { UI::Widgets::Banner(UI::Widgets::Tone::Warning, text); };
   const bool native_dlss = last_draws.native_dlss < RECENT_PRESENTS;
   if (native_dlss)
      warn("The game's own DLSS is on, which cuts HDR and leaves no place for Luma's upscalers and Frame Generation. Turn it off in the game's video settings.");
   if (last_draws.tonemap < RECENT_PRESENTS && !native_dlss)
   {
      const SrFallback fallback = device_data.game->sr_fallback;
      if (FG::ShouldGenerate())
      {
         if (last_draws.taa >= RECENT_PRESENTS)
            warn("Frame Generation needs Anti Aliasing set to TSSAA (8TX), or another mode with TAA, in the game's video settings.");
         else if (fallback == SrFallback::DeferredRendering)
            warn("Frame Generation needs Deferred Rendering off in the game's video settings.");
         else if (fallback == SrFallback::ResolutionScale && !SR::IsActive())
            warn("Frame Generation without DLSS, FSR, XeSS or Luma TAA needs Resolution Scale set to Off in the game's video settings.");
         if (frame_generation.can_run && scaling.refusal != ScaleRefusal::None && frame_generation.async_post_process != 0.f)
            warn("Frame Generation may not run: Luma can't turn off the asynchronous post process in this version of the game.");
      }
      if (SR::IsActive())
      {
         const bool refused = scaling.refusal != ScaleRefusal::None;
         const bool lowers_scale = scaling.adaptive || RenderScale < 1.f;
         if (refused && lowers_scale)
            warn("Render Scale stays at 100%, it doesn't work with this version of the game.");
         if (last_draws.taa >= RECENT_PRESENTS || fallback == SrFallback::NoJitter)
            warn("DLSS, FSR, XeSS and Luma TAA need Anti Aliasing set to TSSAA (8TX) in the game's video settings.");
         else if (refused && fallback == SrFallback::ResolutionScale)
            warn("DLSS, FSR, XeSS and Luma TAA need Resolution Scale set to Off in the game's video settings.");
         else if (fallback == SrFallback::DeferredRendering)
            warn("DLSS, FSR, XeSS and Luma TAA need Deferred Rendering off in the game's video settings.");
         else if (fallback == SrFallback::Failed && lowers_scale)
            warn("The upscaler isn't running, so the game's anti-aliasing shows the scene at Render Scale. Luma.log has the reason.");
      }
   }
   if (AmbientOcclusion != int32_t(Youngblood::AmbientOcclusion::Vanilla) && last_draws.composite < RECENT_PRESENTS && last_draws.occlusion >= RECENT_PRESENTS)
      warn("XeGTAO needs Directional Occlusion enabled in the game's video settings.");
   if (SR::IsRayReconstructionActive() && last_draws.composite < RECENT_PRESENTS && last_draws.traced_composite >= RECENT_PRESENTS)
      warn("DLSS Ray Reconstruction needs Ray Tracing enabled in the game's video settings.");
   if (last_draws.shading_rate < RECENT_PRESENTS)
      warn("NVIDIA Adaptive Shading is on and lowers the image's detail. Turn it off in the game's video settings.");
}

#if DEVELOPMENT
void DrawDevelopment(DeviceData& device_data)
{
   const auto& game = *device_data.game;
   const Camera camera = device_data.GetFrameInfo().camera;
   constexpr float DEGREES = 57.29578f;
   UI::Widgets::Property("Super Resolution", std::format("{} frames, {} resets, {} of the game's TAA, now because of: {}", sr_frames.upscaled.load(), sr_frames.resets.load(), sr_frames.fallback.load(), Youngblood::SR_FALLBACK_NAMES[size_t(game.sr_fallback.load())]));
   UI::Widgets::Property("Ray Reconstruction", std::format("{}, {} frames with guides, {} upscaled in a job before their composite's, the last one without because of: {}", SR::IsRayReconstructionActive() ? "on" : "off", guided_frames.load(), guide_refusals.early_taas.load(), Youngblood::GUIDE_REFUSAL_NAMES[size_t(guide_refusals.last.load())]));
   UI::Widgets::Property("Camera", std::format("phase {}, jitter {:.4f} {:.4f} px, vertical FOV {:.1f}, near {:.4f} m, far {:.0f} m", game.jitter_phase.load(), camera.jitter_pixels.x, camera.jitter_pixels.y, camera.vert_fov * DEGREES, camera.near_plane, camera.far_plane));
   const EngineScale asked = GetEngineScale();
   const Math::uint2 render_size = scaling.render_size, output_size = scaling.output_size;
   UI::Widgets::Property("Render Scale", std::format("{}, {}x{} to {}x{}, {} jitter phases, mip bias {:.2f}, refused because of: {}", asked.min_fraction.x > 0.f ? "adaptive" : "fixed", render_size.x, render_size.y, output_size.x, output_size.y, asked.jitter_phases, asked.mip_bias, SCALE_REFUSAL_NAMES[size_t(scaling.refusal.load())]));
   UI::Widgets::Property("Frame Generation", std::format("{}, {} frames without the UI, asynchronous post process {}, adaptive target {:.1f} FPS", frame_generation.has_inputs ? "inputs" : "no inputs", frame_generation.hudless_frames.load(), frame_generation.async_post_process.load(), frame_generation.target_fps.load()));
   UI::Widgets::Property("Paused", !pause_location.game ? "not known in this build" : (Youngblood::IsPaused(pause_location) ? "yes: no frames are generated" : "no"));
   UI::Widgets::Property("SMAA", std::format("{} frames, {} with predication", game.smaa_frames.load(), game.smaa_predicated.load()));
   UI::Widgets::Property("Ambient Occlusion", std::format("{} frames, {} restarts, {}, fallback: {}", ambient_occlusion.frames.load(), ambient_occlusion.restarts.load(), ambient_occlusion.has_velocity ? "velocity" : "no velocity", Youngblood::AO_FALLBACK_NAMES[size_t(ambient_occlusion.fallback.load())]));
}

void RegisterDevValues()
{
   Trace::RegisterValue("fg.has_inputs", [] { return double(last_draws.taa < RECENT_PRESENTS && frame_generation.has_inputs); });
   Trace::RegisterValue("fg.paused", [] { return double(Youngblood::IsPaused(pause_location)); }); // The game's, with frame generation off too
   Trace::RegisterValue("fg.async_post_process", [] { return double(frame_generation.async_post_process); });
   Trace::RegisterValue("latency.turn_present_ms", [] { return first_turn.present_ms.load(); });
   Trace::RegisterValue("fg.target_fps", [] { return double(frame_generation.target_fps); });
   Trace::RegisterCounter("fg.hudless_frames", &frame_generation.hudless_frames);
   Trace::RegisterValue("scale.render_width", [] { return double(scaling.render_size.load().x); });
   Trace::RegisterValue("scale.render_height", [] { return double(scaling.render_size.load().y); });
   Trace::RegisterValue("scale.output_width", [] { return double(scaling.output_size.load().x); });
   Trace::RegisterValue("scale.output_height", [] { return double(scaling.output_size.load().y); });
   Trace::RegisterValue("scale.jitter_phases", [] { return double(GetEngineScale().jitter_phases); });
   Trace::RegisterValue("scale.mip_bias", [] { return double(GetEngineScale().mip_bias); });
   Trace::RegisterValue("scale.adaptive", [] { return double(scaling.adaptive.load()); });
   Trace::RegisterValue("scale.gpu_ms", [] { return scaling.engine ? double(*scaling.engine->gpu_time) * 1e-3 : 0.0; });
   Trace::RegisterCounter("scale.upscaled_frames", &sr_frames.upscaled);
   Trace::RegisterCounter("scale.fallback_frames", &sr_frames.fallback);
   Trace::RegisterCounter("scale.resets", &sr_frames.resets);
   Trace::RegisterCounter("sr.guided_frames", &guided_frames); // With Ray Reconstruction's guides
   Trace::RegisterCounter("sr.early_taas", &guide_refusals.early_taas);
   for (size_t i = 1; i < guide_refusals.counts.size(); i++)
      Trace::RegisterCounter(Youngblood::GUIDE_REFUSAL_COUNTERS[i], &guide_refusals.counts[i]);
   Trace::RegisterCounter("scale.occlusion_restarts", &ambient_occlusion.restarts);
   Trace::RegisterValue("scale.refusal", [] { return double(scaling.refusal.load()); }); // ScaleRefusal
}
#endif

// ---- Settings ----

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

constexpr std::array<std::string_view, size_t(Youngblood::AmbientOcclusion::Count)> AMBIENT_OCCLUSION_LABELS = {"Vanilla", "XeGTAO"};

const Setting SETTINGS[] = {
   {
      .key = "RenderScale",
      .label = "Render Scale (%)",
      .tooltip = "The resolution the game renders at, upscaled by DLSS/FSR/XeSS or Luma TAA. Replaces the game's Resolution Scale while they run.\nFor a scale that follows the frame rate, set Resolution Scale to Adaptive in the game's video settings.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 1.f,
      .range = Range{Youngblood::MIN_RENDER_SCALE, 1.f},
      .format = FormatPercent,
      .source = Binding{&RenderScale},
   },
   {
      .key = "AdaptiveTargetFPS",
      .label = "Adaptive Target FPS",
      .tooltip = "The frame rate the game's Adaptive Resolution Scale tries to hold by lowering the resolution, with DLSS/FSR/XeSS or Luma TAA.\nOnly counts rendered frames, not the ones Frame Generation adds.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 60,
      .range = Range{30, 240},
      .source = Binding{&AdaptiveTargetFps},
      .live = true,
   },
   {
      .key = "AdaptiveMinScale",
      .label = "Adaptive Minimum Scale (%)",
      .tooltip = "The lowest scale the game's Adaptive Resolution Scale can drop to, with DLSS/FSR/XeSS or Luma TAA.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = Youngblood::MIN_RENDER_SCALE,
      .range = Range{Youngblood::MIN_RENDER_SCALE, 1.f},
      .format = FormatPercent,
      .source = Binding{&AdaptiveMinScale},
   },
#if DEVELOPMENT
   {
      .key = "AdaptivePattern",
      .label = "Adaptive Pattern",
      .tooltip = "Scales that don't follow the frame rate, to test their changes. Only with the game's Adaptive Resolution Scale. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = PATTERN_LABELS,
      .source = Binding{&AdaptivePattern},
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
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces the game's SMAA with Luma's (sharper, more complete edges; requires Anti Aliasing set to SMAA in the game's video settings; not used with DLSS/FSR/XeSS or Luma TAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .source = Binding{&SmaaEnable},
      .live = true,
   },
   {
      .key = "RCASSharpness",
      .label = "RCAS Sharpness",
      .tooltip = "Sharpening applied on top of DLSS/FSR/XeSS, Luma TAA or the game's anti-aliasing (0 = off). Replaces the game's Sharpening, which has no effect.",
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
      .key = "RRRayJitter",
      .label = "RR Ray Jitter",
      .tooltip = "With Ray Reconstruction the reflections' rays follow the jitter. Off: the game's own offsets. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RRRayJitter},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTRayOffset",
      .label = "RT Ray Offset",
      .tooltip = "The reflections' rays start closer to the surface, with and without Ray Reconstruction. Off: the game's own distance. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RTRayOffset},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTAllLights",
      .label = "RT All Lights",
      .tooltip = "What the reflections see off the screen gets all of the frame's lights, those behind the camera too. Off: the lights at the edge of the screen, as in the game. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&RTAllLights},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTHitView",
      .label = "RT Hit View",
      .tooltip = "The highlights in the reflections as seen from the surface that mirrors them. Off: as seen from the camera, as in the game. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RTHitView},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTHitAmbient",
      .label = "RT Hit Ambient",
      .tooltip = "The ambient light that a surface in a reflection mirrors comes from where it mirrors to. Off: from its normal, as in the game. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RTHitAmbient},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RRWideLobe",
      .label = "RR Wide Lobe",
      .tooltip = "With Ray Reconstruction the reflections' rays take nearly all of the directions of a rough surface. Off: three quarters, as in the game. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&RRWideLobe},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTFilterFix",
      .label = "RT Filter Fix",
      .tooltip = "Without Ray Reconstruction the reflections' blur leaves out the rays that missed. Off: they count as black, as in the game. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RTFilterFix},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTFilterSky",
      .label = "RT Filter Sky",
      .tooltip = "The reflections' blur leaves out the sky's pixels, which hold whatever was in memory. With RT Filter Fix, without Ray Reconstruction. Off: they count, as in the game. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&RTFilterSky},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTFilterSurface",
      .label = "RT Filter Surface",
      .tooltip = "The reflections' blur leaves out pixels of another normal or smoothness, and the sky's. With RT Filter Fix, without Ray Reconstruction. Off: only the distance counts, as in the game. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RTFilterSurface},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTEvenNoise",
      .label = "RT Even Noise",
      .tooltip = "Without Ray Reconstruction the reflections' rays spread evenly over neighboring pixels. Off: at random, as in the game. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&RTEvenNoise},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RTGlassLayers",
      .label = "RT Glass Layers",
      .tooltip = "Each pane of glass shows its own reflections, and a third one behind two others only its image based light. Off: panes behind each other all show the sum, as in the game. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&RTGlassLayers},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RROpaqueColor",
      .label = "RR Color Before Transparency",
      .tooltip = "Ray Reconstruction's guide of the transparents, for the presets E and F. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RROpaqueColor},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RRBlurGuide",
      .label = "RR Depth of Field Guide",
      .tooltip = "Ray Reconstruction's guide of the depth of field, for the presets E and F. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&RRBlurGuide},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "RRMatrices",
      .label = "RR Matrices",
      .tooltip = "Other forms of the camera's matrices, to see which one Ray Reconstruction wants. Frame Generation gets them too. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = MATRIX_LABELS,
      .source = Binding{&RRMatrices},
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
      .tooltip = "Strength of the game's own color grading (1 = vanilla, 0 = neutral).",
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
      .key = "AmbientOcclusion",
      .label = "Ambient Occlusion",
      .tooltip = "Replaces the game's Directional Occlusion with XeGTAO (cleaner). Requires Directional Occlusion enabled in the game's video settings.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = int32_t(Youngblood::AmbientOcclusion::XeGTAO),
      .enum_labels = AMBIENT_OCCLUSION_LABELS,
      .source = Binding{&AmbientOcclusion},
      .live = true,
   },
#if DEVELOPMENT
   {
      .key = "AORadius",
      .label = "Radius",
      .tooltip = "XeGTAO's radius, scaled. Not saved.",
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
      .key = "AOPower",
      .label = "Power",
      .tooltip = "XeGTAO's power, scaled: higher is darker. Not saved.",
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
#endif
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
      .source = Binding{&cb_luma_global_settings.GameSettings.HideGameplayUI},
      .live = true,
      .save_value = KeepDefault,
   },
};

template <bool ADAPTIVE>
std::optional<std::string> ScaleDisabled()
{
   if (scaling.refusal != ScaleRefusal::None)
      return "Not available with this version of the game.";
   if (!SR::IsActive())
      return "Enable Super Resolution first.";
   if (scaling.adaptive == ADAPTIVE)
      return std::nullopt;
   return ADAPTIVE ? "Set Resolution Scale to Adaptive in the game's video settings first." : "The game's Resolution Scale is set to Adaptive.";
}

std::optional<std::string> VideoBoostDisabled()
{
   return Settings::Get<bool>("VideoAutoHDREnable") ? std::optional<std::string>() : "Enable Video AutoHDR first.";
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "youngblood_render_scale", .setting = "RenderScale", .check = ScaleDisabled<false>},
   {.id = "youngblood_adaptive_target", .setting = "AdaptiveTargetFPS", .check = ScaleDisabled<true>},
   {.id = "youngblood_adaptive_minimum", .setting = "AdaptiveMinScale", .check = ScaleDisabled<true>},
   {.id = "youngblood_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
};
} // namespace

void Luma::Game::Init()
{
   SetInfo(Info{
      .version = "2.0.0",
      .description = DESCRIPTION,
      .credits = CREDITS,
      .links = LINKS,
      .state = DevelopmentState::WorkInProgress,
   });

   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);

   // The scene, its history, the post process and the tonemapped image. Core's patch of the compute shaders that write them keeps the format's range.
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R11G11B10_FLOAT}, .misdeclared_storage_shaders = {REFLECTIONS_RAYGEN}, .size_filters = Resources::Upgrade::SizeFilters::All, .filter_upgrade_resource = FilterUpgrade});

   using File = std::pair<std::string_view, std::vector<std::pair<std::string_view, std::string_view>>>; // Its passes: name, entry
   for (const auto& [file, passes] : {File{"Luma_Youngblood_AO.hlsl", {{"Youngblood_AOInputs", "inputs_cs"}, {"Youngblood_AOApply", "apply_cs"}}},
           File{"Luma_Youngblood_SRInputs.hlsl", {{"Youngblood_SRInputs", "inputs_cs"}, {"Youngblood_SRMask", "mask_cs"}, {"Youngblood_SROutlines", "outlines_cs"}, {"Youngblood_SRExposure", "exposure_cs"}, {"Youngblood_SROutput", "output_cs"}, {"Youngblood_SRSanitize", "sanitize_cs"}, {"Youngblood_SRScaled", "scaled_cs"}, {"Youngblood_SRBlur", "blur_cs"}, {"Youngblood_SRTiles", "tiles_cs"}, {"Youngblood_SRHistory", "history_cs"}}},
           File{"Luma_Youngblood_RayReconstruction.hlsl", {{"Youngblood_RRGuides", "guides_cs"}, {"Youngblood_RROpaque", "opaque_cs"}, {"Youngblood_RRBlur", "blur_cs"}}},
           File{"Luma_Youngblood_Hudless.hlsl", {{"Youngblood_Hudless", "hudless_cs"}}}})
   {
      for (const auto& [name, entry] : passes)
         Shaders::Files::AddCustom({.name = name, .file = file, .target = "cs_5_0", .entry = entry});
   }
   for (const auto name : {"youngblood_motion_vectors", "youngblood_depth", "youngblood_output", "youngblood_velocity_tiles", "youngblood_reactive", "youngblood_reactivity_even", "youngblood_reactivity_odd", "youngblood_scene_copy", "youngblood_smaa_predication", "youngblood_ao_depth", "youngblood_ao_normals", "youngblood_ao_motion", "youngblood_ao_occlusion", "youngblood_ao", "youngblood_exposure", "youngblood_diffuse_albedo", "youngblood_specular_albedo", "youngblood_normals_roughness", "youngblood_hit_distance", "youngblood_opaque_color", "youngblood_blur_guide"})
      DB::RegisterRuntimeTexture(name, DB::Invalidation::SwapchainResize | DB::Invalidation::Idle); // Not with the render size, which an adaptive scale changes all the time
   Effects::SMAA::SetFeatures({.morphological_edges = true, .edgeness_predication = true});

   SetOptions(Options{
      .smaa = true,
      .xegtao = true,
      // Sharper mips with an upscaler.
      .samplers = {.upgrade = true, .bias_only = true},
      .patching = {.patch_sync = PatchScene, .patch_ray_tracing = PatchRays},
      .swapchain = {.upgrade_buffer = true},
      // The final pass writes the game's code values, for a 2.2 display. It has scaled the scene by game / UI paper white (UI draw type 2).
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = false, .ray_reconstruction = true},
      .fg = {.enable = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      // A message box would take the game's mouse, and Core's Vulkan backend still asserts where it has no implementation
      .notifications = {.silent_asserts = true},
      .vulkan = {.upscalers = true}, // The device extensions that they need
      .supported_apis = {Api::Vulkan},
   });

   Events events = {.on_init_device = OnInitDevice, .on_present = OnPresent, .on_draw_settings = DrawSettings};
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
   RegisterDevValues();
#endif
   SetEvents(events);
   SetEvents(Vulkan::Events{.on_shader_draw = {
                               {MOTION_BLUR_CS, MotionBlur},
                               {MOTION_BLUR_HIGH_CS, MotionBlur},
                               {MOTION_BLUR_LOW_CS, MotionBlur},
                               {TONEMAP_CS, Tonemap},
                               {FINAL, Final},
                               {FINAL_CS, Final},
                               {UI_FROSTED_GLASS, LastImageUI<2>},
                               {UI_BLUR, LastImageUI<1>},
                               {UI_DEPTH_CULLED, DepthCulledUI},
                               {VIDEO, MarkDrawn<&LastDraws::video>},
                               {SHADING_RATE_DATA_CS, MarkDrawn<&LastDraws::shading_rate>},
                               {PARTICLE_DISTORTION, SkipParticleDistortion},
                               {SSDO_CS, Ssdo},
                               {SSDO_TAA, SsdoTaa},
                               {ENVIRONMENT_PROBES_CS, KeepAlbedo},
                               {DEFERRED_COMPOSITE_CS, DeferredComposite},
                               {WATER_VERTICES_CS, WaterVertices},
                               {DEPTH_OF_FIELD, DepthOfField},
                               {PRE_TAA_COMPOSITE_CS, PreTaaComposite},
                               {PRE_TAA_GLOWS_CS, PreTaaGlows},
                               {VELOCITY_TILES_CS, KeepVelocity},
                               {TAA_CS, Taa},
                               {NO_TAA_CS, KeepDepth},
                               {NATIVE_DLSS_CS, MarkDrawn<&LastDraws::native_dlss>},
                               {SMAA_EDGES, SmaaEdges},
                               {SMAA_WEIGHTS, SmaaWeights},
                               {SMAA_BLEND, SmaaBlend},
                               {FXAA, MarkScaled},
                            }});

#if DEVELOPMENT
   static constexpr std::pair<std::string_view, std::span<const uint32_t>> NAMES[] = {
      {"TAA CS", TAA_CS},
      {"No TAA CS", NO_TAA_CS},
      {"Native DLSS Inputs CS", NATIVE_DLSS_CS},
      {"Water Vertices CS", WATER_VERTICES_CS},
      {"Depth of Field Downsample", DEPTH_OF_FIELD},
      {"Pre-TAA Composite CS", PRE_TAA_COMPOSITE_CS},
      {"Pre-TAA Glows CS", PRE_TAA_GLOWS_CS},
      {"Velocity Tiles CS", VELOCITY_TILES_CS},
      {"Motion Blur CS", MOTION_BLUR_CS},
      {"Motion Blur High CS", MOTION_BLUR_HIGH_CS},
      {"Motion Blur Low CS", MOTION_BLUR_LOW_CS},
      {"Exposure CS", EXPOSURE_CS},
      {"Tonemap CS", TONEMAP_CS},
      {"Shading Rate Data CS", SHADING_RATE_DATA_CS},
      {"Final", FINAL},
      {"Final CS", FINAL_CS},
      {"Video", VIDEO},
      {"Particle Distortion", PARTICLE_DISTORTION},
      {"Environment Probes CS", ENVIRONMENT_PROBES_CS},
      {"Deferred Composite CS", DEFERRED_COMPOSITE_CS},
      {"SSDO CS", SSDO_CS},
      {"SSDO TAA", SSDO_TAA},
      {"SSR Trace CS", SSR_CS},
      {"Depth of Field TAA", DEPTH_OF_FIELD_TAA},
      {"Depth Upsample", DEPTH_UPSAMPLE},
      {"UI Frosted Glass", UI_FROSTED_GLASS},
      {"UI Blur", UI_BLUR},
      {"UI Depth Culled", UI_DEPTH_CULLED},
      {"FXAA", FXAA},
      {"SMAA Edges", SMAA_EDGES},
      {"SMAA Weights", SMAA_WEIGHTS},
      {"SMAA Blend", SMAA_BLEND},
   };
   for (const auto& [name, hashes] : NAMES)
      Shaders::Database::SetDebugName(name, hashes);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
