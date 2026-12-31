#include "Luma.hpp"
#include "AmbientOcclusion.hpp"
#include "Draw/Draw.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Effects/LowLatency/LowLatency.hpp"
#include "Effects/RCAS/Vulkan/VulkanRcas.hpp"
#include "Effects/SMAA/Vulkan/VulkanSmaa.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Effects/XeGTAO/Vulkan/VulkanXeGTAO.hpp"
#include "Engine.hpp"
#include "PauseState.hpp"
#include "ResolutionScale.hpp"
#include "ScaleTrap.hpp"
#include "SceneShaders.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderOutputClamp.hpp"
#include "TaaInputs.hpp"
#include "TonemapCanvas.hpp"
#include "Trace/DebugDraw.hpp"
#include "Trace/Trace.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "UI/UI.hpp"
#include "Videos.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <expected>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <safetyhook.hpp>

using namespace Luma;
using Doom::AoFallback;
using Doom::SceneFallback;
using Game::DrawResult;
using Game::Vulkan::Call;
using Resources::Database::Vulkan::Image;
namespace DB = Resources::Database;
namespace FG = Effects::FG;
namespace SR = Effects::SR;

namespace {
// Why a frame kept the game's TAA while super resolution is on
enum class Fallback : uint8_t
{
   None,
   NoJitter, // Another anti-aliasing mode
   ResolutionScale, // Not the one Luma asked for
   Asynchronous, // A post process that Luma can't follow
   Inputs,
   Exposure,
   Failed,
   Count,
};

constexpr auto FALLBACK_NAMES = std::to_array<std::string_view>({"none", "no jitter", "the game's resolution scale", "asynchronous post process", "inputs", "exposure", "a pass or the upscaler failed"});
static_assert(FALLBACK_NAMES.size() == size_t(Fallback::Count));

// Why a frame's final pass read the game's R11G11B10_FLOAT canvas
enum class CanvasFallback : uint8_t
{
   None,
   NoTonemap,
   Off, // Or the vanilla tonemap
   Effects,
   Inputs,
   Failed,
   OtherImage,
   Count,
};

constexpr auto CANVAS_FALLBACK_NAMES = std::to_array<std::string_view>({"none", "no tonemap in the frame", "off, or the vanilla tonemap", "an effect that the game draws", "inputs", "a pass failed", "the final pass reads another image"});
static_assert(CANVAS_FALLBACK_NAMES.size() == size_t(CanvasFallback::Count));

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
} // namespace

struct Luma::Game::GameDeviceData
{
   // Written where the game records its frame
   bool upscaled = false; // This frame, until its final pass
   bool upscaled_previous = false; // The one before
   uint64_t upscaled_frame = 0;
   uint64_t exposure_frame = 0; // 0: never written
   uint64_t reactivity_frame = 0; // The same
   uint32_t reactivity_index = 0; // Of REACTIVITY_TEXTURES, the last one that was written
   VkImage depth_of_field_scene = VK_NULL_HANDLE; // What the depth of field drew into this frame, null without it
   bool has_scene_copy = false; // Of that image, from before it
   bool generates = false; // This frame has frame generation's inputs, until its final pass
   bool scaled = false; // The last scene that Luma read was below 100%
   VkImage accumulation = VK_NULL_HANDLE; // The TAA's target of the last frame that was upscaled from below 100%
#if DEVELOPMENT
   std::array<VkImage, 6> scene_images = {}; // Below 100%, what the TAA had, until something else is drawn into it
   std::array<std::atomic<VkImage>, 2> accumulations = {}; // The game's two
#endif
   Doom::SceneTwin scene; // Of the upscaler, then of the last motion blur, until the tonemap
   std::optional<Doom::ImageTwin> canvas; // Of the last tonemap, until the next final pass
   CanvasFallback canvas_fallback = CanvasFallback::NoTonemap; // The same
   std::optional<Doom::ImageTwin> effects_image; // Of the last tonemap that Luma can't draw for its effects, the game's image alone: for SMAA
   bool fills_canvas = false; // The last tonemap drew the whole of its target
   Image tonemap_depth; // Of the last tonemap, for SMAA
   bool has_smaa = false; // "doom_smaa" has the canvas, from the game's SMAA edges to its blend
   bool has_visibility = false; // Luma's ambient occlusion, from the game's SSDO to the pass that reads it
   Image velocity; // The game's, from its map of the largest ones to the SSDO
   Doom::AoHistory occlusion_history;

   // This frame's, then the last finished one's, which the overlay reads
   bool has_scene = false;
   bool has_taa = false;
   bool has_ssdo = false; // Its last one is in `ambient_occlusion`
   std::atomic<bool> last_scene = false;
   std::atomic<bool> last_taa = false;
   std::atomic<Fallback> fallback = Fallback::None;
   std::atomic<int32_t> last_phase = -1;
   std::atomic<uint32_t> resets = 0;
   std::atomic<CanvasFallback> last_canvas_fallback = CanvasFallback::NoTonemap;
   std::atomic<uint32_t> canvases = 0; // Final passes that read Luma's
   std::atomic<uint32_t> smaa_frames = 0;
   std::atomic<uint32_t> smaa_predicated = 0;
   std::atomic<SceneFallback> last_scene_fallback = SceneFallback::NoUpscaler;
   std::atomic<uint32_t> scenes = 0; // Tonemaps that read Luma's
   std::atomic<bool> packed_canvas = false; // The last tonemap's target 1 is still R11G11B10_FLOAT. For GameSettings.PackedCanvas.
};

namespace {
constexpr std::string_view DESCRIPTION =
   "Luma for \"DOOM\" (2016) is developed by DristoforColumb and is open source and free.\n"
   "It adds HDR, replaces TAA with DLSS, FSR 3/4, XeSS or Luma TAA upscaling, SMAA with Luma's own and Directional Occlusion with XeGTAO or GT-VBAO, and adds DLSS, FSR and XeSS frame generation.\n"
   "It needs the Vulkan renderer (DOOMx64vk.exe).\n"
   "Set Anti-Aliasing in the video settings to TSSAA (8TX) and Resolution Scale to 100% for DLSS, FSR, XeSS and Luma TAA, or Anti-Aliasing to SMAA for Luma's SMAA, and enable Directional Occlusion Quality for XeGTAO and GT-VBAO.\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "SMAA (Iryoku)", "XeGTAO (Intel)", "GT-VBAO (Mirko Salm)", "AMD FidelityFX (RCAS + FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS"};
constexpr Game::Link LINKS[] = {{"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};

// The game's archive has each shader twice, the second one built with AMD's extensions
using Hashes = std::array<uint32_t, 2>;
constexpr Hashes TAA = {0x09C364F3, 0x57C6407B};
constexpr Hashes TAA_CS = {0xC4BCF39F, 0x2066E6DC};
constexpr Hashes DEPTH_OF_FIELD = {0x01A85E21, 0x601BFA0C}; // Its first pass, a downsample
constexpr Hashes DEPTH_OF_FIELD_CS = {0x35883B5C, 0xB9BA5B8D};
constexpr Hashes TONEMAP = {0xF600527E, 0x8E5C37DB};
constexpr Hashes TONEMAP_CS = {0xCB514BD3, 0xA45A133F};
// The game's SMAA, after the tonemap: from its target 1 into its target 0, which the final pass reads then
constexpr Hashes SMAA_EDGES = {0x80C25EDF, 0x579BCF20};
constexpr Hashes SMAA_WEIGHTS = {0xA9EBDA59, 0xCE583B60};
constexpr Hashes SMAA_BLEND = {0xABD6644B, 0xA93BA713};
constexpr Hashes FINAL = {0x49CBC37F, 0x7084C05A};
constexpr Hashes FINAL_CS = {0xD57DFEB6, 0x0E532E71};
// The SSDO at low, medium and high quality, with the same bindings
constexpr std::array<uint32_t, 6> SSDO = {0x414BDA0B, 0x5CBEB4E9, 0x667260E3, 0x0A52275A, 0x5E89B276, 0xC370790E};
constexpr std::array<uint32_t, 6> SSDO_CS = {0x03B41318, 0x18C3A165, 0xD14D1036, 0x0BD6BE05, 0xB934A3E4, 0xC2E6F146};
constexpr Hashes VELOCITY_TILES = {0xF3DB36F3, 0xAE87AAF4}; // Before the SSDO, with the motion blur on
constexpr Hashes SSDO_COMPOSITE = {0x5E85237B, 0x02F29781};
constexpr Hashes SSDO_COMPOSITE_CS = {0xD4A69060, 0x7D3EBCF7};
// All with the same bindings: high, medium and low quality, then the same as compute shaders
constexpr std::array<uint32_t, 12> MOTION_BLUR = {0x2AB648CD, 0x00DF0BF0, 0x406669EA, 0x6CC9EC2E, 0xF00F3391, 0xD12529FD, 0xA69BDD18, 0xBC877D42, 0xB6C11DED, 0xC6F890B3, 0x5BA33F8D, 0x7C19AA3C};
// A blur of the whole scene after the motion blur ("r_blurGaussian"), in place
constexpr std::array<uint32_t, 4> GAUSSIAN_BLUR = {0x46919716, 0x156FB5A6, 0xBD016BAA, 0x82737AB6};
// The UI that magnifies or blurs the last tonemapped image, by that image's binding
constexpr std::array<uint32_t, 4> LAST_IMAGE_UI_3 = {0xC2AD3387, 0x5FEE7703, 0x65496A06, 0xC21288D5};
constexpr std::array<uint32_t, 4> LAST_IMAGE_UI_4 = {0xAA02113A, 0x62382DDB, 0x1910C2FB, 0x351F8350};
constexpr std::array<uint32_t, 2> LAST_IMAGE_WIPE = {0x5E903C09, 0x22E482F3}; // The loading screen's
constexpr Hashes VIDEO = {0x337E3D53, 0xEA7F2585};
// Added to the UI or the world, or in a color
constexpr Hashes VIDEO_ADDITIVE = {0x3F9B321E, 0x9B4668E9};
constexpr Hashes VIDEO_COLOR_BLEND = {0xB8011355, 0x3C78F6E3};

float RenderScale = 1.f;
int32_t SmaaEnable = 1; // 0 or 1
float RcasSharpness = 0.f;
int32_t AmbientOcclusion = int32_t(Doom::AmbientOcclusion::XeGTAO);
constexpr float REACTIVE_SCALE = 1.f, REACTIVE_THRESHOLD = 0.2f; // AMD's defaults
constexpr float REACTIVE_CHANGE = 0.05f; // Since the previous frame. Without it static glass and lamps lose their history.
#if DEVELOPMENT
Doom::AoTuning AoScale; // Of the method's own
int32_t AoQuality = int32_t(Doom::AO_QUALITY);
int32_t AoDenoisePasses = int32_t(Doom::AO_DENOISE_PASSES);
int32_t ReactiveMask = 1; // 0 or 1
float ReactiveScale = REACTIVE_SCALE;
float ReactiveThreshold = REACTIVE_THRESHOLD;
float ReactiveChange = REACTIVE_CHANGE;
int32_t SceneColor16 = 1; // 0 or 1
int32_t TonemapCanvas16 = 1; // 0 or 1
int32_t MvDebugView = Trace::DebugDraw::MV_VIEW_OFF;
int32_t WaitAtFrameStart = 1; // 0: Core waits after the present, as in a game that doesn't tell where its frames start
constexpr int32_t MV_VIEW_REACTIVE = Trace::DebugDraw::MV_VIEW_FIRST_MASK;
constexpr std::array<std::string_view, 3> MV_VIEW_LABELS = {"Off", "Motion Vectors", "Reactive Mask"};
#else
constexpr int32_t ReactiveMask = 1;
constexpr float ReactiveScale = REACTIVE_SCALE;
constexpr float ReactiveThreshold = REACTIVE_THRESHOLD;
constexpr float ReactiveChange = REACTIVE_CHANGE;
constexpr int32_t SceneColor16 = 1;
constexpr int32_t TonemapCanvas16 = 1;
constexpr Doom::AoTuning AoScale;
#endif

// ---- The scene below the output's size ----

// What Luma asks the engine for
struct EngineScale
{
   Math::float2 fraction = {1.f, 1.f};
   float bias = 0.f;
   uint32_t jitter_phases = Doom::JITTER_PHASES;
};

struct
{
   std::optional<Doom::Engine> engine; // From Init on
   std::atomic<ScaleRefusal> refusal = ScaleRefusal::None;
   std::mutex mutex;
   EngineScale asked; // Written on the engine's main thread
   // Of the TAA's last draw
   std::atomic<Math::uint2> output_size; // 0: none yet
   std::atomic<Math::uint2> render_size;
} scaling;

EngineScale GetEngineScale()
{
   std::scoped_lock lock(scaling.mutex);
   return scaling.asked;
}

// Of the last finished frame, for the overlay and the dev tools
struct
{
   std::atomic<bool> has_ssdo = false;
   std::atomic<bool> has_velocity = false;
   std::atomic<uint32_t> restarts = 0; // Of the history
   std::atomic<AoFallback> fallback = AoFallback::None;
} ambient_occlusion;

// The last tonemaps' targets that hold a full size image, though the engine still tells their readers its fraction.
// The UI reads them on another thread than the tonemap's.
struct
{
   std::mutex mutex;
   Doom::ImageSet<4> images;
   std::atomic<bool> used = false; // Since the first upscaled frame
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
   if (!full_images.used)
      return false;
   std::scoped_lock lock(full_images.mutex);
   return full_images.images.Has(GetHandle(image));
}

void RefuseScale(ScaleRefusal reason, std::string_view detail = {})
{
   ScaleRefusal none = ScaleRefusal::None;
   if (scaling.refusal.compare_exchange_strong(none, reason))
      Log::Warning("DOOM: Render Scale stays at 100%: {}{}{}", SCALE_REFUSAL_NAMES[size_t(reason)], detail.empty() ? "" : ", ", detail);
}

// On the engine's main thread, before it sets up a frame: the only place that writes its variables
void OnEngineFrame()
{
   static Doom::CVars cvars;
   static Doom::ScaleControl control;
   static const bool found = cvars.Find(*scaling.engine);
   if (!found)
   {
      RefuseScale(ScaleRefusal::Variables, "one is missing");
      return;
   }
   const float ratio = RenderScale;
   const uint32_t scaled_phases = Doom::GetScaledJitterPhases(ratio);
   const Math::uint2 size = scaling.output_size;
   std::optional<Doom::ScaleTarget> target;
   // Not before a TAA that Luma saw
   if (ratio < 1.f && size.x != 0 && scaling.refusal == ScaleRefusal::None && Settings::IsEnabled() && SR::IsActive() && cvars.GetAntiAliasing() == Doom::TSSAA)
      target = Doom::ScaleTarget{.fraction = {Doom::FindFraction(size.x, ratio), Doom::FindFraction(size.y, ratio)}, .bias = std::log2(ratio)};
   if (!control.Update(cvars, target))
   {
      RefuseScale(ScaleRefusal::Variables);
      target.reset();
   }
   if (!Doom::SetJitterPhases(*scaling.engine, target ? scaled_phases : Doom::JITTER_PHASES))
   {
      RefuseScale(ScaleRefusal::JitterPhases);
      target.reset();
      control.Update(cvars, target);
   }
   std::scoped_lock lock(scaling.mutex);
   scaling.asked = (target ? EngineScale{.fraction = target->fraction, .bias = target->bias, .jitter_phases = scaled_phases} : EngineScale());
}

bool IsLumaScale(const Math::float4& resolution_scale)
{
   return Doom::IsScaled(resolution_scale) && Doom::IsFraction(resolution_scale, GetEngineScale().fraction);
}

// ---- Super resolution, in place of the game's TAA ----

constexpr float METERS_PER_UNIT = 0.0254f; // Inches, as in id's engines: the player's eyes are at 87 units ("pm_normalViewHeight")
constexpr uint64_t MAX_FRAME_GAP = 2; // Presents between two frames in a row, as the game may record a frame before the last one's present
constexpr float SCENE_PEAK = 128.f; // The game's TAA has it as the scene's range too

// The game has these passes as draws and as dispatches, which may be on a queue that can't draw
ShaderStage GetStage(const Call& call)
{
   return call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
}

std::array<uint32_t, 3> GetGroups(Math::uint2 size)
{
   return {(size.x + 7) / 8, (size.y + 7) / 8, 1};
}

Math::uint2 GetSize2D(const Image& image)
{
   const VkExtent3D size = image.GetSize();
   return {size.width, size.height};
}

// What the game bound for the call, in its descriptor set
Image FindImage(const Call& call, uint32_t binding)
{
   return DB::Vulkan::FindBoundImage(call.command_buffer, GetStage(call), 0, binding);
}

// What the call writes: a draw's target, or a dispatch's image
Image FindTarget(const Call& call, uint32_t slot, uint32_t binding)
{
   return call.dispatch ? FindImage(call, binding) : DB::Vulkan::FindBoundTarget(call.command_buffer, slot);
}

// What Core knows of the image behind it: its format, the one the game asked for if Core upgraded it (`game_format`, else VK_FORMAT_UNDEFINED), and its
// swapchain. Null if it's gone.
std::shared_ptr<const Tracking::Vulkan::Image> FindTracked(const Call& call, const Image& image)
{
   const auto [dispatch, recorded] = Tracking::Vulkan::FindCommandBuffer(call.command_buffer);
   return recorded && image ? dispatch->objects->images.Find(image.image) : nullptr;
}

// Luma's own texture, null without one
Image FindLumaImage(const Call& call, uint64_t name)
{
   const auto texture = DB::FindTexture(call.device, name);
   return texture ? Image(*texture) : Image();
}

template <typename Value>
bool ReadConstants(const Call& call, uint32_t binding, Value* value)
{
   return DB::Vulkan::ReadBoundCBuffer(call.command_buffer, GetStage(call), 0, binding, std::as_writable_bytes(std::span(value, 1)));
}

// A pass of Luma's that is a draw or a dispatch, as the game's
struct ScreenPass
{
   std::string_view name;
   uint64_t pixel_shader = 0;
   uint64_t compute_shader = 0;
   Draw::Vulkan::Inputs inputs;
   std::array<Image, 2> targets; // The second one is optional
   std::array<uint32_t, 2> registers = {0, 1}; // Of the targets in the compute shader
   Math::uint2 size; // What is drawn of the targets
};

bool DrawPass(const Call& call, const ScreenPass& pass)
{
   if (!call.dispatch)
      return Draw::Vulkan::DrawFullscreen(call.command_buffer, {.name = pass.name, .vertex_shader = "Copy_VS"_h, .pixel_shader = pass.pixel_shader, .inputs = pass.inputs, .target = pass.targets[0], .second_target = pass.targets[1], .viewport_size = pass.size});
   std::array<Image, Draw::Vulkan::MAX_OUTPUTS> outputs;
   for (size_t i = 0; i < pass.targets.size(); i++)
      outputs[pass.registers[i]] = pass.targets[i];
   return Draw::Vulkan::DispatchCompute(call.command_buffer, {.name = pass.name, .shader = pass.compute_shader, .inputs = pass.inputs, .outputs = outputs, .groups = GetGroups(pass.size)});
}

#if DEVELOPMENT
// ---- What a scaled scene breaks (ScaleTrap.hpp) ----

Doom::ScaleTrap scale_trap;
std::atomic<uint32_t> trapped_draws = 0;
std::atomic<uint32_t> corrected_wipes = 0;

void ReportScale(uint32_t hash, Doom::ScaleError error)
{
   if (!scale_trap.Add(hash, error))
      return;
   trapped_draws++;
   Log::Warning("DOOM: Render Scale, 0x{:08X}: {}", hash, Doom::SCALE_ERROR_NAMES[size_t(error)]);
}

// Of the draw's target: the viewport, cut by the scissor
std::optional<Math::uint2> GetDrawnSize(const Call& call)
{
   const auto [dispatch, recorded] = Tracking::Vulkan::FindCommandBuffer(call.command_buffer);
   if (!recorded || recorded->state.viewports.empty() || recorded->state.scissors.empty())
      return std::nullopt;
   const VkViewport& viewport = recorded->state.viewports[0];
   const VkExtent2D& scissor = recorded->state.scissors[0].extent;
   return Math::uint2{std::min(uint32_t(viewport.width), scissor.width), std::min(uint32_t(std::abs(viewport.height)), scissor.height)};
}

// Whatever isn't between the TAA and the tonemap, on any thread
void TrapSceneDraw(const Call& call)
{
   const auto& game = *call.device_data->game;
   for (const uint32_t hash : call.hashes)
   {
      if (hash == 0)
         continue;
      if (std::ranges::contains(Doom::OTHER_MODES, hash))
         ReportScale(hash, Doom::ScaleError::WrongMode);
      if (const Doom::HistoryReader* reader = Doom::FindHistoryReader(hash))
      {
         const VkImage image = FindImage(call, reader->binding).image;
         const VkImage first = game.accumulations[0], second = game.accumulations[1];
         if (first && second && image != first && image != second)
            ReportScale(hash, Doom::ScaleError::OtherHistory);
      }
   }
}

void TrapPostDraw(const Call& call)
{
   auto& game = *call.device_data->game;
   const ShaderStage stage = GetStage(call);
   const uint32_t hash = call.hashes[size_t(stage)];
   if (call.dispatch)
      ReportScale(hash, Doom::ScaleError::WrongMode);
   const Doom::PostProgram* program = Doom::FindPostProgram(hash);
   if (!program)
      ReportScale(hash, Doom::ScaleError::UnknownProgram);

   const Doom::PostProgram* vertex_program = Doom::FindPostProgram(call.hashes[size_t(ShaderStage::Vertex)]);
   const bool reads_scene = (program && program->reads_scene) || (vertex_program && vertex_program->reads_scene);
   Image target = DB::Vulkan::FindBoundTarget(call.command_buffer, 0);
   constexpr uint32_t BINDINGS = 19; // More than any has
   for (uint32_t binding = 0; binding < BINDINGS; binding++)
   {
      const Image image = FindImage(call, binding);
      // The last one of a dispatch is what it writes
      if (image && call.dispatch)
         target = image;
      // The motion blur has Luma's in their place
      if (image && std::ranges::contains(game.scene_images, image.image) && !reads_scene && !std::ranges::contains(MOTION_BLUR, hash) && !(call.dispatch && image.usage & VK_IMAGE_USAGE_STORAGE_BIT))
         ReportScale(hash, Doom::ScaleError::ScaledImage);
   }
   const Math::float2 fraction = GetEngineScale().fraction;
   const auto drawn = call.dispatch ? std::optional(Math::uint2{call.dispatch->x, call.dispatch->y}) : GetDrawnSize(call);
   if (target)
   {
      if (drawn && Doom::IsScaledArea(*drawn, GetSize2D(target), fraction, call.dispatch ? 8 : 1))
         ReportScale(hash, Doom::ScaleError::ScaledArea);
      std::ranges::replace(game.scene_images, target.image, VkImage(VK_NULL_HANDLE));
   }
   for (const ShaderStage reader : {stage, ShaderStage::Vertex})
   {
      const uint32_t reader_hash = call.hashes[size_t(reader)];
      const Doom::PostProgram* found = reader_hash ? Doom::FindPostProgram(reader_hash) : nullptr;
      std::array<Math::float4, 5> rows;
      if (!found || found->constant.kind == Doom::ScaleConstant::Kind::None ||
         !DB::Vulkan::ReadBoundCBuffer(call.command_buffer, reader, 0, found->constant.binding, std::as_writable_bytes(std::span(rows).first(found->constant.row + 1))))
         continue;
      if (const std::optional<Doom::ScaleError> error = Doom::CheckConstant(*found, rows[found->constant.row]))
         ReportScale(reader_hash, *error);
   }
}

// Before a callback of the game's draws that Luma knows
void TrapDraw(const Call& call)
{
   if (!full_images.used)
      return;
   const Math::float2 fraction = GetEngineScale().fraction;
   if (!Doom::IsScaled({fraction.x, fraction.y, 1.f, 1.f}))
      return;
   if (Doom::post_process.upscaled)
      TrapPostDraw(call);
   else
      TrapSceneDraw(call);
}

DrawResult TrapOther(const Call& call)
{
   TrapDraw(call);
   return DrawResult::None;
}
#else
void TrapDraw(const Call&) {}
#endif

bool CopyImage(const Call& call, const Image& source, const Image& target)
{
   if (!call.dispatch)
      return Draw::Vulkan::Copy(call.command_buffer, source, target);
   return Draw::Vulkan::DispatchCompute(call.command_buffer, {.name = "Luma Copy", .shader = "Copy_CS"_h, .inputs = {.sources = {&source, 1}}, .outputs = {target}, .groups = GetGroups(GetSize2D(target))});
}

// The upscaler's `output`, sharpened, to `target`, of the same size, and to `game_target` in the game's format if there is one
bool DrawSharpened(const Call& call, const Image& output, const Image& target, const Image& game_target = {})
{
   const Math::uint2 size = GetSize2D(target);
   const Math::float4 params = {float(size.x), float(size.y), RcasSharpness, SCENE_PEAK};
   const Draw::Vulkan::Inputs inputs = {.sources = {&output, 1}, .constants = std::as_bytes(std::span(&params, 1)), .linear_first = true};
   const uint64_t pixel_shader = (game_target ? "DOOM_Native_PS"_h : "DOOM_Upscaled_PS"_h);
   const uint64_t compute_shader = (game_target ? "DOOM_Native_CS"_h : "DOOM_Upscaled_CS"_h);
   return DrawPass(call, {.pixel_shader = pixel_shader, .compute_shader = compute_shader, .inputs = inputs, .targets = {target, game_target}, .size = size});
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
void ShowDebugView(const Call& call, bool copies_depth, bool draws_mask)
{
   using Trace::DebugDraw::ViewMode;
   const int32_t mode = MvDebugView;
   const auto get_target = [&](std::string_view pass, uint32_t pixel_slot, uint32_t compute_slot) {
      return Trace::DebugDraw::PassTarget{.luma_pass = std::format("{}_{}", pass, call.dispatch ? "CS" : "PS"),
         .mode = call.dispatch ? ViewMode::UnorderedAccess : ViewMode::RenderTarget,
         .slot = call.dispatch ? compute_slot : pixel_slot};
   };
   std::optional<Trace::DebugDraw::PassTarget> target;
   if (mode == Trace::DebugDraw::MV_VIEW_MOTION_VECTORS)
      target = copies_depth ? get_target("DOOM_SRScaled", 0, 1) : get_target("DOOM_SRInputs", 1, 1);
   else if (mode == MV_VIEW_REACTIVE && draws_mask)
      target = get_target("DOOM_SRMask", 0, 2);
   Trace::DebugDraw::ShowMvView(mode, target);
}
#endif

std::optional<DB::Vulkan::Texture> GetTexture(VkDevice device, uint64_t name, Math::uint2 size, VkFormat format)
{
   return DB::GetTexture(device, name, size.x, size.y, format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT);
}

// ---- The scene in 16 bit float, from the upscaler to the tonemap ----
// Each pass writes the same to the game's own target, so whatever Luma doesn't draw or can't follow reads that, as it always did.

// Luma's two images of it. The upscaler's output is free once it's been sharpened, so the motion blur's passes go from one to the other.
constexpr std::array<uint64_t, 2> SCENE_TEXTURES = {"doom_upscaled"_h, "doom_output"_h};

void DropScene(Game::GameDeviceData& game, SceneFallback reason)
{
   static std::atomic<uint32_t> logged = 0;
   game.scene.Drop(reason);
   const uint32_t bit = 1u << uint32_t(reason);
   if (reason != SceneFallback::NoUpscaler && reason != SceneFallback::Off && !(logged.fetch_or(bit) & bit))
      Log::Warning("DOOM: the scene stays in the game's own images: {}", Doom::SCENE_FALLBACK_NAMES[size_t(reason)]);
}

// At the TAA
SceneFallback FindSceneFallback(const Call& call)
{
   return Doom::FindSceneFallback(SceneColor16 != 0, scaling.engine ? std::optional(Doom::post_process.can_upscale) : std::nullopt, call.dispatch != nullptr);
}

Doom::ImageTwin GetTwin(const Call& call, const Image& luma_image, const Image& game_image)
{
   return {.luma_image = GetHandle(luma_image), .game_image = GetHandle(game_image), .size = GetSize2D(game_image), .frame = call.device_data->GetFrameInfo().timing.frame_index, .dispatch = call.dispatch != nullptr};
}

void KeepScene(const Call& call, const Image& luma_image, const Image& game_image)
{
   call.device_data->game->scene.Keep(GetTwin(call, luma_image, game_image));
}

struct SceneTextures
{
   Image source;
   Image other; // What the next pass can draw to
};

// Luma's image of what the game bound, if it's of this frame
std::optional<SceneTextures> FindScene(const Call& call, const Image& game_image)
{
   const auto& scene = call.device_data->game->scene;
   for (size_t i = 0; i < SCENE_TEXTURES.size() && game_image; i++)
   {
      const Image image = FindLumaImage(call, SCENE_TEXTURES[i]);
      if (image && Doom::IsTwinOf(scene.drawn, GetTwin(call, image, game_image)))
         return SceneTextures{.source = image, .other = FindLumaImage(call, SCENE_TEXTURES[1 - i])};
   }
   return std::nullopt;
}

// A pass of the game's that changes the scene in place, or as good as: Luma's image is without it from here on
void DropBlurredScene(const Call& call, const Image& game_image)
{
   auto& game = *call.device_data->game;
   if (game.scene.Holds(GetHandle(game_image)))
      DropScene(game, SceneFallback::Blurred);
}

struct TaaImages
{
   Image depth;
   Image velocity;
   Image scene;
   Image opaque;
   Image target;
   Image motion_blur; // The second target
};

std::optional<TaaImages> FindTaaImages(const Call& call, const Math::float4& tex_size)
{
   TaaImages images = {
      .depth = FindImage(call, 2),
      .velocity = FindImage(call, 3),
      .scene = FindImage(call, 4),
      .opaque = FindImage(call, 5),
      .target = FindTarget(call, 0, 7),
      .motion_blur = FindTarget(call, 1, 8),
   };
   for (const Image* image : {&images.depth, &images.velocity, &images.scene, &images.opaque, &images.target, &images.motion_blur})
   {
      const VkExtent3D size = *image ? image->GetSize() : VkExtent3D{};
      if (!*image || image->samples != VK_SAMPLE_COUNT_1_BIT || float(size.width) != tex_size.x || float(size.height) != tex_size.y)
         return std::nullopt;
   }
   images.depth.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   return images;
}

// What the upscalers and frame generation both read
struct SceneInputs
{
   TaaImages images;
   Doom::TaaInputs constants;
   DB::Vulkan::Texture motion_vectors;
   Math::uint2 render_size; // The part of the images that the scene fills, and the motion vectors' size
   bool scaled = false;
   bool has_jitter = false;
   bool for_generation = false; // The depth's copy that frame generation reads is there
};

#if DEVELOPMENT
// The first frame that turns the camera after it stood still, to measure from a mouse event that a script sends
struct
{
   std::atomic<bool> is_next = false; // It's presented next
   std::atomic<double> present_ms = 0.0; // The clock's time at its present call
} first_turn;

// At each frame's TAA, one after the other
void FindTurn(const Doom::TaaLowFrequency& constants)
{
   static std::array<Math::float4, 3> last = {};
   static uint32_t still_frames = 0;
   const std::array<Math::float4, 3> corners = {constants.frustum_top_left, constants.frustum_top_right, constants.frustum_bottom_left};
   float change = 0.f;
   for (size_t i = 0; i < corners.size(); i++)
      change = std::max({change, std::abs(corners[i].x - last[i].x), std::abs(corners[i].y - last[i].y), std::abs(corners[i].z - last[i].z)});
   last = corners;
   constexpr float TURNED = 0.0005f; // In radians, about
   constexpr uint32_t STILL_FRAMES = 6;
   if (change > TURNED && still_frames >= STILL_FRAMES)
      first_turn.is_next = true;
   still_frames = change > TURNED ? 0 : still_frames + 1;
}
#endif

// The motion vectors, and the tags of them, the depth and the camera. At 100% before an upscaler also the TAA's second target, which the motion
// blur reads: below 100% "DrawUpscaled" draws it, without an upscaler the game's TAA.
std::expected<SceneInputs, Fallback> DrawSceneInputs(const Call& call, bool upscales, bool generates)
{
   const VkCommandBuffer commands = call.command_buffer;
   Doom::TaaInputs constants = {.reactive_scale = ReactiveScale, .reactive_threshold = ReactiveThreshold, .reactive_change = ReactiveChange};
   if (!ReadConstants(call, 0, &constants.high) || !ReadConstants(call, 1, &constants.low))
      return std::unexpected(Fallback::Inputs);
#if DEVELOPMENT
   FindTurn(constants.low);
#endif
   scaling.output_size = Math::uint2{uint32_t(constants.high.tex_size.x), uint32_t(constants.high.tex_size.y)};
   const bool scaled = Doom::IsScaled(constants.low.resolution_scale);
   if (scaled && (!upscales || !IsLumaScale(constants.low.resolution_scale)))
      return std::unexpected(Fallback::ResolutionScale);
   if (scaled && !Doom::post_process.can_upscale)
      return std::unexpected(Fallback::Asynchronous);
   constants.previous_origin = Doom::GetPreviousOrigin(constants.high, constants.low);
   // The game's other temporal modes don't jitter: enough for frame generation
   const std::optional<uint32_t> phase = Doom::FindJitterPhase(constants.high, Doom::post_process.phase);
   call.device_data->game->last_phase = phase ? int32_t(*phase) : -1;
   if (!phase && !generates)
      return std::unexpected(Fallback::NoJitter);
   const std::optional<Doom::Projection> projection = Doom::FindProjection(constants.low);
   const std::optional<TaaImages> images = FindTaaImages(call, constants.high.tex_size);
   if (!projection || !images)
      return std::unexpected(Fallback::Inputs);

   const Math::uint2 full_size = GetSize2D(images->target);
   const Math::uint2 size = scaled ? Doom::GetSceneSize(full_size, {constants.low.resolution_scale.x, constants.low.resolution_scale.y}) : full_size;
   // Before the textures: a new size gives up the old ones
   const Camera without_matrices = {.vert_fov = projection->vertical_fov, .near_plane = projection->near_plane * METERS_PER_UNIT, .far_plane = projection->far_plane * METERS_PER_UNIT};
   Camera camera = Doom::FindCamera(constants, METERS_PER_UNIT).value_or(without_matrices);
   camera.jitter_pixels = (phase ? Doom::GetJitter(*phase) : Math::float2());
   call.device_data->SetRenderResolution(size, &camera);
   call.device_data->game->scaled = scaled;
   scaling.render_size = size;
   const auto motion_vectors = GetTexture(call.device, "doom_motion_vectors"_h, size, VK_FORMAT_R16G16_SFLOAT);
   // Frame generation reads the depth at the present, only from a texture of Luma's, and FSR's would take the game's D24S8 for integers. Below
   // 100% the upscalers read it too: of the game's they could reach what is next to the scene.
   const bool copies_depth = scaled || !upscales; // In the pass of the motion vectors
   const auto depth_copy = ((copies_depth || generates) ? GetTexture(call.device, "doom_depth"_h, size, VK_FORMAT_R32_SFLOAT) : std::nullopt);
   if (!motion_vectors || (copies_depth && !depth_copy))
      return std::unexpected(Fallback::Failed);
#if DEVELOPMENT
   ShowDebugView(call, copies_depth, upscales && DrawsMask(call.device));
#endif
   const std::array<Image, 2> sources = {images->depth, images->velocity};
   const Draw::Vulkan::Inputs inputs = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true};
   bool drew = false;
   if (copies_depth)
      drew = DrawPass(call, {.pixel_shader = "DOOM_SRScaled_PS"_h, .compute_shader = "DOOM_SRScaled_CS"_h, .inputs = inputs, .targets = {*motion_vectors, *depth_copy}, .registers = {1, 3}, .size = size});
   else
      drew = DrawPass(call, {.pixel_shader = "DOOM_SRInputs_PS"_h, .compute_shader = "DOOM_SRInputs_CS"_h, .inputs = inputs, .targets = {images->motion_blur, *motion_vectors}, .size = size});
   if (!drew)
      return std::unexpected(Fallback::Failed);

   const bool has_copy = depth_copy && (copies_depth || CopyImage(call, images->depth, *depth_copy));
   const Image depth = has_copy ? Image(*depth_copy) : images->depth;
   DB::TagResource(commands, DB::Scene::DEPTH, depth);
   DB::TagResource(commands, DB::Scene::MOTION_VECTORS, *motion_vectors);
   return SceneInputs{.images = *images,
      .constants = constants,
      .motion_vectors = *motion_vectors,
      .render_size = size,
      .scaled = scaled,
      .has_jitter = phase.has_value(),
      .for_generation = generates && has_copy};
}

// Below 100%, what the rest of the frame and the next one read of the upscaler's `output`: it, sharpened, in a texture of Luma's, at the scene's
// size in the game's accumulation buffer, and the motion blur's vectors, for the whole output
bool DrawUpscaled(const Call& call, const SceneInputs& scene, const Image& output, bool in_16_bit)
{
   const TaaImages& images = scene.images;
   const Math::uint2 size = GetSize2D(images.target);
   const Math::uint2 tiles = Doom::GetTileMapSize(size);
   const auto upscaled = GetTexture(call.device, "doom_upscaled"_h, size, in_16_bit ? VK_FORMAT_R16G16B16A16_SFLOAT : images.target.format);
   const auto velocity_depth = GetTexture(call.device, "doom_velocity_depth"_h, size, images.motion_blur.format);
   const auto velocity_tiles = GetTexture(call.device, "doom_velocity_tiles"_h, tiles, VK_FORMAT_R16G16_SFLOAT);
   if (!upscaled || !velocity_depth || !velocity_tiles)
      return false;

   const std::array<Image, 2> sources = {images.depth, images.velocity};
   const Draw::Vulkan::Inputs vectors = {.sources = sources, .constants = std::as_bytes(std::span(&scene.constants, 1)), .linear_first = true};
   const Image upscaled_source = *upscaled;
   const Math::float4 history_params = {float(scene.render_size.x), float(scene.render_size.y), 0.f, SCENE_PEAK};
   const Draw::Vulkan::Inputs from_upscaled = {.sources = {&upscaled_source, 1}, .constants = std::as_bytes(std::span(&history_params, 1)), .linear_first = true};
   if (!Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DOOM_SRTiles_CS"_h, .inputs = vectors, .outputs = {Image(), Image(), Image(), Image(), *velocity_tiles}, .groups = {tiles.x, tiles.y, 1}}) ||
      !DrawPass(call, {.pixel_shader = "DOOM_SRBlur_PS"_h, .compute_shader = "DOOM_SRBlur_CS"_h, .inputs = vectors, .targets = {*velocity_depth}, .size = size}) ||
      !DrawSharpened(call, output, *upscaled) ||
      !DrawPass(call, {.pixel_shader = "DOOM_UpscaledHistory_PS"_h, .compute_shader = "DOOM_UpscaledHistory_CS"_h, .inputs = from_upscaled, .targets = {images.target}, .size = scene.render_size}))
      return false;
   if (in_16_bit)
      KeepScene(call, *upscaled, images.target);
   return true;
}

// At 100%: the upscaler's `output`, sharpened, in 16 bit and in the game's accumulation buffer
bool DrawNative(const Call& call, const Image& output, const Image& target)
{
   const auto scene = GetTexture(call.device, "doom_upscaled"_h, GetSize2D(target), VK_FORMAT_R16G16B16A16_SFLOAT);
   if (!scene || !DrawSharpened(call, output, *scene, target))
      return false;
   KeepScene(call, *scene, target);
   return true;
}

// What the game's R11G11B10_FLOAT couldn't hold, in place, over `size`. An image that shaders can't write stays as it is.
void CleanScene(const Call& call, const Image& scene, Math::uint2 size)
{
   Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DOOM_SRColor"_h, .outputs = {scene}, .groups = GetGroups(size)});
}

// What the reactive mask compares with in the next frame
constexpr std::array<uint64_t, 2> REACTIVITY_TEXTURES = {"doom_reactivity_even"_h, "doom_reactivity_odd"_h};

Fallback DrawSuperResolution(const Call& call, const SceneInputs& scene, VkImage depth_of_field_scene)
{
   auto& game = *call.device_data->game;
   const VkCommandBuffer commands = call.command_buffer;
   const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
   const TaaImages& images = scene.images;
   if (!scene.has_jitter)
      return Fallback::NoJitter;
   // Never an upscaler with its own auto exposure
   const Image exposure = FindLumaImage(call, "doom_exposure"_h);
   if (!exposure || game.exposure_frame == 0 || frame - game.exposure_frame > MAX_FRAME_GAP)
      return Fallback::Exposure;

   const Math::uint2 size = GetSize2D(images.target);
   const bool uses_mask = UsesMask(call.device);
   const auto mask = DrawsMask(call.device) ? GetTexture(call.device, "doom_reactive"_h, scene.render_size, VK_FORMAT_R8_UNORM) : std::nullopt;
   // The same one in every frame: the game alternates its TAA targets (DLSS Best Practices OUT-4)
   const auto output = GetTexture(call.device, "doom_output"_h, size, VK_FORMAT_R16G16B16A16_SFLOAT);
   if ((uses_mask && !mask) || !output)
      return Fallback::Failed;

   CleanScene(call, images.scene, scene.render_size); // The mask reads it too

   if (mask)
   {
      const uint32_t index = game.reactivity_index ^ 1;
      const auto reactivity = GetTexture(call.device, REACTIVITY_TEXTURES[index], scene.render_size, VK_FORMAT_R8_UNORM);
      const auto previous = GetTexture(call.device, REACTIVITY_TEXTURES[index ^ 1], scene.render_size, VK_FORMAT_R8_UNORM);
      if (!reactivity || !previous)
         return Fallback::Failed;
      Doom::TaaInputs constants = scene.constants;
      constants.has_reactivity = game.reactivity_frame != 0 && frame - game.reactivity_frame <= MAX_FRAME_GAP && !previous->created ? 1.f : 0.f;
      std::array<Image, 7> sources = {images.depth, images.velocity, images.scene, images.opaque, exposure, *previous, scene.motion_vectors};
      // Of another image it was after the last frame's TAA ("r_dofTAA 0"): not in this scene
      if (depth_of_field_scene == images.scene.image)
      {
         // The blur isn't a transparent. Without the copy nothing is one, as the upscalers restart when the mask comes and goes.
         const Image copy = game.has_scene_copy ? FindLumaImage(call, "doom_scene_copy"_h) : Image();
         sources[2] = copy ? copy : images.opaque;
      }
      const Draw::Vulkan::Inputs inputs = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = true};
      const bool drew = DrawPass(call, {.pixel_shader = "DOOM_SRMask_PS"_h, .compute_shader = "DOOM_SRMask_CS"_h, .inputs = inputs, .targets = {*mask, *reactivity}, .registers = {2, 5}, .size = scene.render_size});
      if (drew)
      {
         game.reactivity_index = index;
         game.reactivity_frame = frame;
      }
      if (uses_mask && !drew)
         return Fallback::Failed;
   }

   DB::TagResource(commands, DB::Sr::COLOR, images.scene);
   DB::TagResource(commands, DB::Sr::OUTPUT, *output);
   DB::TagResource(commands, DB::Sr::EXPOSURE, exposure);
   if (uses_mask)
      DB::TagResource(commands, DB::Sr::REACTIVE, *mask);
   // A loading screen has no TAA. A video may not have the final pass either, which "upscaled_previous" needs.
   const bool reset = !game.upscaled_previous || frame - game.upscaled_frame > MAX_FRAME_GAP || scene.motion_vectors.created;
   if (!SR::Draw(commands, {.output_size = size, .render_size = scene.render_size, .reset = reset}))
      return Fallback::Failed;
   const SceneFallback scene_fallback = FindSceneFallback(call);
   const bool in_16_bit = scene_fallback == SceneFallback::None;
   if (scene.scaled)
   {
      if (!DrawUpscaled(call, scene, *output, in_16_bit))
         return Fallback::Failed;
      game.accumulation = images.target.image;
      Doom::post_process.upscaled = true;
      full_images.used = true;
#if DEVELOPMENT
      game.scene_images = {images.depth.image, images.velocity.image, images.scene.image, images.opaque.image, images.target.image, images.motion_blur.image};
      if (const VkImage last = game.accumulations[0]; last != images.target.image)
      {
         game.accumulations[1] = last;
         game.accumulations[0] = images.target.image;
      }
#endif
   }
   else if (!(in_16_bit && DrawNative(call, *output, images.target)) && !DrawSharpened(call, *output, images.target))
      return Fallback::Failed;
   if (!game.scene.drawn)
      DropScene(game, in_16_bit ? SceneFallback::Failed : scene_fallback);
   game.upscaled = true;
   game.upscaled_frame = frame;
   game.resets += reset;
   return Fallback::None;
}

Doom::PauseLocation pause_location; // From Init on

// The pause menu is one opaque layer of the UI over a scene that stands still
bool IsPaused()
{
   return Doom::IsPaused(pause_location);
}

// Whatever is missing, the game's TAA draws, and writes its second target again
DrawResult Taa(const Call& call)
{
   auto& game = *call.device_data->game;
   game.has_taa = true;
   game.last_phase = -1;
   call.device_data->MarkPass(PassMarker::Taa);
   const VkImage depth_of_field_scene = std::exchange(game.depth_of_field_scene, VK_NULL_HANDLE);
   const bool upscales = SR::IsActive();
   const bool generates = FG::ShouldGenerate() && !IsPaused();
   game.fallback = Fallback::None;
   DropScene(game, SceneFallback::NoUpscaler);
   if (!upscales && !generates)
      return DrawResult::None;
   const std::expected<SceneInputs, Fallback> scene = DrawSceneInputs(call, upscales, generates);
   Fallback fallback = Fallback::None;
   if (!scene)
      fallback = scene.error();
   else if (upscales)
      fallback = DrawSuperResolution(call, *scene, depth_of_field_scene);
   game.fallback = fallback;
   game.generates = scene && scene->for_generation;
   // Core generates from Luma's own images alone: with the game's the frame has none, and the next one that has starts over
   if (scene && !game.generates && FG::ShouldGenerate())
   {
      DB::TagResource(call.command_buffer, DB::Scene::DEPTH, scene->images.depth);
      DB::TagResource(call.command_buffer, DB::Scene::MOTION_VECTORS, scene->images.velocity);
   }
   return upscales && fallback == Fallback::None ? DrawResult::Replaced : DrawResult::None;
}

// One of the motion blur's passes from Luma's 16 bit scene, or why not: the game's draw writes its target again then
std::expected<DrawResult, SceneFallback> DrawMotionBlur(const Call& call, const Image& image, const Image& tiles, const Image& velocity_depth)
{
   const std::optional<SceneTextures> scene = FindScene(call, image);
   if (!scene)
      return std::unexpected(SceneFallback::OtherImage);
   if (!scene->other)
      return std::unexpected(SceneFallback::Failed);
   const Image target = FindTarget(call, 0, 4);
   std::array<Math::float4, 3> constants;
   if (!tiles || !velocity_depth || !target || !ReadConstants(call, 0, &constants))
      return std::unexpected(SceneFallback::Inputs);
   const Math::uint2 size = GetSize2D(target);
   if (!Doom::CoversTarget(constants[0], size) || size != GetSize2D(scene->source))
      return std::unexpected(SceneFallback::Inputs);
   // Turned off it's the game's copy, of what Luma's image already has
   if (constants[1].z != 1.f)
   {
      KeepScene(call, scene->source, target);
      return DrawResult::None;
   }

   constexpr std::array<uint64_t, 3> PIXEL = {"DOOM_MotionBlurHigh_PS"_h, "DOOM_MotionBlurMedium_PS"_h, "DOOM_MotionBlurLow_PS"_h};
   constexpr std::array<uint64_t, 3> COMPUTE = {"DOOM_MotionBlurHigh_CS"_h, "DOOM_MotionBlurMedium_CS"_h, "DOOM_MotionBlurLow_CS"_h};
   const size_t quality = Doom::GetBlurQuality(MOTION_BLUR, call.hashes[size_t(GetStage(call))]);
   const std::array<Image, 4> sources = {Image(), tiles, scene->source, velocity_depth}; // The game's bindings
   const Draw::Vulkan::Inputs inputs = {.sources = sources, .constants = std::as_bytes(std::span(constants)), .linear_first = true};
   if (!DrawPass(call, {.pixel_shader = PIXEL[quality], .compute_shader = COMPUTE[quality], .inputs = inputs, .targets = {scene->other, target}, .size = size}))
      return std::unexpected(SceneFallback::Failed);
   KeepScene(call, scene->other, target);
   return DrawResult::Replaced;
}

// Its first pass reads what the TAA wrote, and each reads the two maps of its vectors: Luma's below 100%, for the whole output
DrawResult MotionBlur(const Call& call)
{
   TrapDraw(call);
   auto& game = *call.device_data->game;
   const bool is_scaled = Doom::post_process.upscaled;
   if (!is_scaled && !game.scene.drawn)
      return DrawResult::None;
   constexpr uint32_t TILES = 1, IMAGE = 2, VELOCITY_DEPTH = 3;
   Image tiles = FindImage(call, TILES);
   Image velocity_depth = FindImage(call, VELOCITY_DEPTH);
   const Image image = FindImage(call, IMAGE);
   if (is_scaled)
   {
      tiles = FindLumaImage(call, "doom_velocity_tiles"_h);
      velocity_depth = FindLumaImage(call, "doom_velocity_depth"_h);
   }
   if (game.scene.drawn)
   {
      const std::expected<DrawResult, SceneFallback> result = DrawMotionBlur(call, image, tiles, velocity_depth);
      if (!result)
         DropScene(game, result.error());
      else if (*result == DrawResult::Replaced)
         return DrawResult::Replaced;
   }
   if (!is_scaled)
      return DrawResult::None;
   const Image upscaled = FindLumaImage(call, "doom_upscaled"_h);
   if (upscaled && velocity_depth && tiles)
   {
      const std::array<Draw::Vulkan::BindingOverride, 3> overrides = {{{.binding = TILES, .image = tiles}, {.binding = VELOCITY_DEPTH, .image = velocity_depth}, {.binding = IMAGE, .image = upscaled}}};
      const bool is_first = image && image.image == game.accumulation;
      if (Draw::Vulkan::DrawOriginal(call, std::span(overrides).first(is_first ? 3 : 2)))
         return DrawResult::Replaced;
      // Turned off in the middle of the frame it can't draw either
      if (Settings::IsEnabled())
         RefuseScale(ScaleRefusal::Bindings, "the motion blur");
   }
   return DrawResult::None;
}

// It blurs the scene color that the TAA reads next: keeps what the reactive mask compares from before it
DrawResult DepthOfField(const Call& call)
{
   TrapDraw(call);
   auto& game = *call.device_data->game;
   if (!SR::IsActive())
      return DrawResult::None;
   const Image scene = FindImage(call, 2);
   DropBlurredScene(call, scene); // It draws after the motion blur with "r_dofTAA 0"
   if (scene)
      CleanScene(call, scene, GetSize2D(scene)); // The blur would spread it, and the mask reads the copy
   if (!DrawsMask(call.device))
      return DrawResult::None;
   game.depth_of_field_scene = scene.image;
   const auto copy = scene ? GetTexture(call.device, "doom_scene_copy"_h, GetSize2D(scene), scene.format) : std::nullopt;
   game.has_scene_copy = copy && CopyImage(call, scene, *copy);
   return DrawResult::None;
}

DrawResult GaussianBlur(const Call& call)
{
   TrapDraw(call);
   DropBlurredScene(call, FindImage(call, 1));
   return DrawResult::None;
}

// ---- Ambient occlusion, in place of the game's SSDO ----

// The velocity of what moves on its own: it's drawn with the depth, in an earlier command buffer. Without the motion blur nothing tells where it is.
DrawResult VelocityTiles(const Call& call)
{
   call.device_data->game->velocity = FindImage(call, 3);
   return DrawResult::None;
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

// At half the scene's size, accumulated over the frames, then in "doom_ao", as large as the scene's targets, and in the game's own target of half
// their size
AoFallback DrawAmbientOcclusion(const Call& call, Doom::AmbientOcclusion method)
{
   Doom::SsdoHighFrequency high;
   Doom::SsdoLowFrequency low;
   if (!ReadConstants(call, 0, &high) || !ReadConstants(call, 1, &low))
      return AoFallback::Constants;
   std::array<Image, 3> sources = {FindImage(call, 3), FindImage(call, 4), FindImage(call, 5)}; // Depth, normals, smoothness
   const Image target = FindTarget(call, 0, 8);
   const auto describe = [](const Image& image) { return Doom::AoImage{.size = image ? GetSize2D(image) : Math::uint2(), .is_single_sample = image.samples == VK_SAMPLE_COUNT_1_BIT}; };
   const AoFallback images = Doom::CheckAoImages({describe(sources[0]), describe(sources[1]), describe(sources[2])}, describe(target), target.format == VK_FORMAT_R8_UNORM);
   if (images != AoFallback::None)
      return images;
   sources[0].range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   const Math::uint2 full_size = GetSize2D(sources[0]);

   auto view = Doom::FindAoView(high, low, full_size, method, AoScale);
   if (!view)
      return view.error();
#if DEVELOPMENT
   view->params.quality = Doom::XeGTAO::Quality(AoQuality);
   view->params.denoise_passes = uint32_t(AoDenoisePasses);
#endif
   auto& history = call.device_data->game->occlusion_history;
   const Doom::XeGTAO::Temporal temporal = history.Advance({.inverse_view_matrix = low.inverse_view_matrix,
      .ndc_to_view_mul = view->params.ndc_to_view_mul,
      .scene_size = view->inputs.scene_size,
      .method = method,
      .is_paused = IsPaused(),
      .index = call.device_data->GetFrameInfo().timing.frame_index});
   view->params.noise_index = history.GetNoiseIndex();
   ambient_occlusion.restarts += temporal.reset;
   const Image velocity = FollowImage(call, std::exchange(call.device_data->game->velocity, {}), full_size);
   ambient_occlusion.has_velocity = bool(velocity);
   if (velocity)
      view->inputs.velocity_scale = {low.resolution_scale.z, low.resolution_scale.w};

   const Math::uint2 size = {view->params.width, view->params.height};
   const auto depth = GetTexture(call.device, "doom_ao_depth"_h, size, VK_FORMAT_R32_SFLOAT);
   const auto normals = GetTexture(call.device, "doom_ao_normals"_h, size, VK_FORMAT_R8G8B8A8_SNORM);
   const auto motion = GetTexture(call.device, "doom_ao_motion"_h, size, VK_FORMAT_R16G16_SFLOAT);
   const auto occlusion = GetTexture(call.device, "doom_ao_occlusion"_h, size, VK_FORMAT_R16_SFLOAT);
   const auto visibility = GetTexture(call.device, "doom_ao"_h, full_size, VK_FORMAT_R16_SFLOAT);
   if (!depth || !normals || !motion || !occlusion || !visibility)
      return AoFallback::Texture;
   const std::span<const std::byte> constants = std::as_bytes(std::span(&view->inputs, 1));
   const std::array<Image, 3> from_game = {sources[0], sources[1], velocity};
   const std::array<Image, 5> results = {*occlusion, *depth, sources[0], sources[1], sources[2]};
   const Image half_source = *visibility;
   const bool drew = Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DOOM_AOInputs_CS"_h, .inputs = {.sources = from_game, .constants = constants}, .outputs = {*depth, *normals, *motion}, .groups = GetGroups(size)}) &&
      Doom::XeGTAO::Vulkan::Draw(call.command_buffer, *depth, *occlusion, view->params, *normals, &temporal, *motion) &&
      Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DOOM_AOApply_CS"_h, .inputs = {.sources = results, .constants = constants}, .outputs = {*visibility}, .groups = GetGroups(view->inputs.scene_size)}) &&
      DrawPass(call, {.pixel_shader = "DOOM_AOHalf_PS"_h, .compute_shader = "DOOM_AOHalf_CS"_h, .inputs = {.sources = {&half_source, 1}, .constants = constants}, .targets = {target}, .size = size});
   return drew ? AoFallback::None : AoFallback::Failed;
}

void SetAoFallback(AoFallback reason)
{
   static std::atomic<uint32_t> logged = 0;
   ambient_occlusion.fallback = reason;
   const uint32_t bit = 1u << uint32_t(reason);
   if (reason != AoFallback::None && !(logged.fetch_or(bit) & bit))
      Log::Warning("DOOM: Ambient Occlusion falls back because of: {}", Doom::AO_FALLBACK_NAMES[size_t(reason)]);
}

DrawResult Ssdo(const Call& call)
{
   TrapDraw(call);
   auto& game = *call.device_data->game;
   game.has_ssdo = true;
   const auto method = Doom::AmbientOcclusion(AmbientOcclusion);
   const bool replaces = method != Doom::AmbientOcclusion::Vanilla;
   const AoFallback fallback = replaces ? DrawAmbientOcclusion(call, method) : AoFallback::None;
   SetAoFallback(fallback);
   game.has_visibility = replaces && fallback == AoFallback::None;
   if (!game.has_visibility)
      game.occlusion_history.Drop();
   return game.has_visibility ? DrawResult::Replaced : DrawResult::None;
}

// The only reader of the SSDO, or of the game's temporal filter of it. It samples at the scene's coordinates, so the occlusion can have any size.
DrawResult SsdoComposite(const Call& call)
{
   TrapDraw(call);
   if (!std::exchange(call.device_data->game->has_visibility, false))
      return DrawResult::None;
   const uint32_t binding = call.dispatch ? 3 : 1;
   const Image occlusion = FindImage(call, binding);
   const Image visibility = FindLumaImage(call, "doom_ao"_h);
   if (occlusion && visibility && occlusion.format == VK_FORMAT_R8_UNORM && Doom::IsHalfSize(GetSize2D(occlusion), GetSize2D(visibility)))
   {
      const Draw::Vulkan::BindingOverride change = {.binding = binding, .image = visibility};
      if (Draw::Vulkan::DrawOriginal(call, {&change, 1}))
         return DrawResult::Replaced;
   }
   SetAoFallback(AoFallback::Composite);
   return DrawResult::None;
}

struct TonemapCall
{
   Doom::TonemapInputs inputs;
   Image exposure;
};

std::optional<TonemapCall> FindTonemapInputs(const Call& call)
{
   TonemapCall found;
   auto& [high, low, exposure_scale] = found.inputs;
   if (!ReadConstants(call, call.dispatch ? 0 : 2, &high) || !ReadConstants(call, call.dispatch ? 1 : 3, &low))
      return std::nullopt;
   if (!call.dispatch)
   {
      // The vertex shader's (0xBC49CB5C), which reads the exposure
      Math::float4 control;
      if (!DB::Vulkan::ReadBoundCBuffer(call.command_buffer, ShaderStage::Vertex, 0, 0, std::as_writable_bytes(std::span(&control, 1))))
         return std::nullopt;
      exposure_scale.x = std::max(0.f, control.x * 8.f - 7.f);
   }
   found.exposure = call.dispatch ? FindImage(call, 2) : DB::Vulkan::FindBoundImage(call.command_buffer, ShaderStage::Vertex, 0, 1);
   return found.exposure ? std::optional(found) : std::nullopt;
}

// The exposure of the scene the upscaler reads next frame: at the TAA the game's own is still this one too
void DrawExposure(const Call& call, const TonemapCall& tonemap)
{
   constexpr size_t TONEMAP_PARMS = 4;
   const auto exposure = GetTexture(call.device, "doom_exposure"_h, {1, 1}, VK_FORMAT_R32_SFLOAT);
   const Math::float4 inputs = {.x = tonemap.inputs.high[TONEMAP_PARMS].x * tonemap.inputs.exposure_scale.x};
   if (exposure && Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DOOM_SRExposure"_h, .inputs = {.sources = {&tonemap.exposure, 1}, .constants = std::as_bytes(std::span(&inputs, 1))}, .outputs = {*exposure}}))
      call.device_data->game->exposure_frame = call.device_data->GetFrameInfo().timing.frame_index;
}

constexpr uint32_t TONEMAP_SCENE = 5;

// The tonemap's textures, by the pixel shader's bindings: the compute shader's are one lower
uint32_t GetTonemapBinding(const Call& call, uint32_t binding)
{
   return call.dispatch ? binding - 1 : binding;
}

// The tonemap in the game's place: to Luma's 16 bit canvas, and what the game's draw writes to its own targets. After a failure the game's draw
// writes these again. `scene`: Luma's, or null for the game's.
CanvasFallback DrawTonemap(const Call& call, const TonemapCall& tonemap, const Image& scene)
{
   constexpr uint32_t DEPTH = 16;
   auto& game = *call.device_data->game;
   const Image target = FindTarget(call, 1, 18);
   const Math::uint2 drawn = (target ? Doom::GetScaledSize(GetSize2D(target), tonemap.inputs.low[0]) : Math::uint2());
   game.fills_canvas = target && drawn == GetSize2D(target);
   game.tonemap_depth = FindImage(call, GetTonemapBinding(call, DEPTH));
   if (!Doom::CanDrawTonemap(tonemap.inputs))
   {
      if (target && Doom::StartsAtCorner(tonemap.inputs))
         game.effects_image = GetTwin(call, target, target);
      return CanvasFallback::Effects;
   }
   constexpr uint32_t FIRST_SOURCE = 4, SOURCES = 10, EXPOSURE = 2;
   std::array<Image, SOURCES> sources;
   sources[EXPOSURE] = tonemap.exposure;
   for (uint32_t i = FIRST_SOURCE; i < SOURCES; i++)
   {
      sources[i] = FindImage(call, GetTonemapBinding(call, i));
      if (!sources[i])
         return CanvasFallback::Inputs;
   }
   if (scene)
      sources[TONEMAP_SCENE] = scene;
   const Image vanilla = call.dispatch ? Image() : DB::Vulkan::FindBoundTarget(call.command_buffer, 0);
   if (!target || (!call.dispatch && !vanilla))
      return CanvasFallback::Inputs;
   const auto canvas = GetTexture(call.device, "doom_canvas"_h, GetSize2D(target), VK_FORMAT_R16G16B16A16_SFLOAT);
   if (!canvas)
      return CanvasFallback::Failed;

   const Draw::Vulkan::Inputs inputs = {.sources = sources, .constants = std::as_bytes(std::span(&tonemap.inputs, 1)), .linear_first = true};
   const Image canvas_source = *canvas;
   bool drew = false;
   if (call.dispatch)
      drew = Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DOOM_Tonemap_CS"_h, .inputs = inputs, .outputs = {*canvas, target}, .groups = GetGroups(drawn)});
   else
      drew = Draw::Vulkan::DrawFullscreen(call.command_buffer, {.vertex_shader = "Copy_VS"_h, .pixel_shader = "DOOM_Tonemap_PS"_h, .inputs = inputs, .target = *canvas, .second_target = vanilla, .viewport_size = drawn}) &&
         Draw::Vulkan::DrawFullscreen(call.command_buffer, {.vertex_shader = "Copy_VS"_h, .pixel_shader = "DOOM_TonemapDither_PS"_h, .inputs = {.sources = {&canvas_source, 1}}, .target = target, .viewport_size = drawn});
   if (!drew)
      return CanvasFallback::Failed;
   game.canvas = GetTwin(call, *canvas, target);
   return CanvasFallback::None;
}

// The game's own tonemap, of Luma's scene
bool DrawGameTonemap(const Call& call, const Image& scene)
{
   const Draw::Vulkan::BindingOverride change = {.binding = GetTonemapBinding(call, TONEMAP_SCENE), .image = scene};
   return Draw::Vulkan::DrawOriginal(call, {&change, 1});
}

DrawResult Tonemap(const Call& call)
{
   TrapDraw(call);
   auto& game = *call.device_data->game;
   const bool upscaled = std::exchange(Doom::post_process.upscaled, false);
   if (full_images.used)
   {
      if (!call.dispatch)
         SetFullImage(DB::Vulkan::FindBoundTarget(call.command_buffer, 0), upscaled);
      SetFullImage(FindTarget(call, 1, 18), upscaled);
   }
   if (const Image target = FindTarget(call, 1, 18))
      game.packed_canvas.store(target.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32, std::memory_order_relaxed);
   game.has_scene = true;
   game.canvas.reset();
   game.effects_image.reset();
   game.has_smaa = false;
   game.canvas_fallback = CanvasFallback::Off;
   std::optional<SceneTextures> scene;
   if (game.scene.drawn)
   {
      scene = FindScene(call, FindImage(call, GetTonemapBinding(call, TONEMAP_SCENE)));
      if (!scene)
         DropScene(game, SceneFallback::OtherImage);
      game.scene.drawn.reset();
   }
   const bool draws = TonemapCanvas16 != 0 && Resources::LumaCBuffers::cb_luma_global_settings.GameSettings.HDRTonemap;
   const bool upscales = SR::IsActive();
   if (draws || upscales)
   {
      const std::optional<TonemapCall> tonemap = FindTonemapInputs(call);
      if (tonemap && upscales)
         DrawExposure(call, *tonemap);
      if (draws)
         game.canvas_fallback = tonemap ? DrawTonemap(call, *tonemap, scene ? scene->source : Image()) : CanvasFallback::Inputs;
   }
   const bool drew = game.canvas_fallback == CanvasFallback::None || (scene && DrawGameTonemap(call, scene->source));
   if (scene && !drew)
      DropScene(game, SceneFallback::Failed);
   game.scenes += scene && drew;
   return drew ? DrawResult::Replaced : DrawResult::None;
}

// ---- SMAA, in place of the game's ----

// The canvas, if the game's image has the same color. With effects that Luma's tonemap can't draw the game's image itself.
Image FindSmaaSource(const Call& call, const Image& game_image)
{
   const Image canvas = FindLumaImage(call, "doom_canvas"_h);
   if (!game_image)
      return {};
   const auto& game = *call.device_data->game;
   if (canvas && Doom::IsTwinOf(game.canvas, GetTwin(call, canvas, game_image)))
      return canvas;
   return Doom::IsTwinOf(game.effects_image, GetTwin(call, game_image, game_image)) ? game_image : Image();
}

// Raises SMAA's threshold away from the depth's edges. Null without a depth that fits.
Image DrawPredication(const Call& call, Math::uint2 size)
{
   Image depth = FollowImage(call, std::exchange(call.device_data->game->tonemap_depth, {}), size);
   if (!depth)
      return {};
   depth.range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   const auto edgeness = GetTexture(call.device, "doom_smaa_predication"_h, size, VK_FORMAT_R16_SFLOAT);
   if (!edgeness || !Draw::Vulkan::DispatchCompute(call.command_buffer, {.shader = "DOOM_SMAAPredication"_h, .inputs = {.sources = {&depth, 1}}, .outputs = {*edgeness}, .groups = GetGroups(size)}))
      return {};
   return *edgeness;
}

// All of SMAA, from the canvas to "doom_smaa". The game's own draws if it can't: with the vanilla tonemap, or below the full resolution, where the rest
// of the image is an old one's.
DrawResult SmaaEdges(const Call& call)
{
   TrapDraw(call);
   auto& game = *call.device_data->game;
   game.has_smaa = false;
   if (SmaaEnable == 0 || !game.fills_canvas)
      return DrawResult::None;
   const Image tonemapped = FindSmaaSource(call, FindImage(call, 1));
   if (!tonemapped)
      return DrawResult::None;
   const Math::uint2 size = GetSize2D(tonemapped);
   const auto output = GetTexture(call.device, "doom_smaa"_h, size, VK_FORMAT_R16G16B16A16_SFLOAT);
   if (!output)
      return DrawResult::None;
   const Image predication = DrawPredication(call, size);
   game.has_smaa = Effects::SMAA::Vulkan::Draw(call.command_buffer, tonemapped, *output, {.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true}, {}, predication);
   game.smaa_frames += game.has_smaa;
   game.smaa_predicated += game.has_smaa && predication;
   return game.has_smaa ? DrawResult::Replaced : DrawResult::None;
}

// The top of the tonemapped canvas ("GetGammaCanvasPeak()" at the game's paper white)
float GetCanvasPeak()
{
   const auto& settings = Resources::LumaCBuffers::cb_luma_global_settings;
   return settings.DisplayMode == 1 ? std::pow(settings.PeakWhiteNits / std::max(settings.GamePaperWhiteNits, 1.f), 1.f / 2.2f) : 1.f;
}

DrawResult SmaaWeights(const Call& call)
{
   TrapDraw(call);
   return call.device_data->game->has_smaa ? DrawResult::Replaced : DrawResult::None;
}

// Luma's result, sharpened, to the game's target, for what else reads it, and to the final pass
DrawResult SmaaBlend(const Call& call)
{
   TrapDraw(call);
   auto& game = *call.device_data->game;
   if (!std::exchange(game.has_smaa, false))
      return DrawResult::None;
   const Image source = FindImage(call, 3);
   const Image target = DB::Vulkan::FindBoundTarget(call.command_buffer, 0);
   // For RCAS: SMAA is done reading it. After a tonemap with effects it's only made here.
   const auto canvas = (FindSmaaSource(call, source) ? GetTexture(call.device, "doom_canvas"_h, GetSize2D(source), VK_FORMAT_R16G16B16A16_SFLOAT) : std::nullopt);
   Image output = FindLumaImage(call, "doom_smaa"_h);
   if (output && target && canvas)
   {
      // An upscaler's scene has been sharpened already
      if (!game.upscaled && Effects::RCAS::Vulkan::Draw(call.command_buffer, output, *canvas, RcasSharpness, GetCanvasPeak()))
         output = *canvas;
      if (Draw::Vulkan::DrawFullscreen(call.command_buffer, {.vertex_shader = "Copy_VS"_h, .pixel_shader = "DOOM_TonemapDither_PS"_h, .inputs = {.sources = {&output, 1}}, .target = target}))
      {
         game.canvas = GetTwin(call, output, target);
         return DrawResult::Replaced;
      }
   }
   // The game's edges and weights weren't drawn: its blend would read old ones
   return source && target && CopyImage(call, source, target) ? DrawResult::Replaced : DrawResult::None;
}

struct FinalCall
{
   std::array<std::array<Math::float4, 3>, 2> constants; // The game's two buffers
   Image canvas; // The game's
   Image ui;
   Image target;
};

std::optional<FinalCall> FindFinalInputs(const Call& call)
{
   FinalCall found = {.canvas = FindImage(call, 2), .ui = FindImage(call, 3), .target = FindTarget(call, 0, 4)};
   if (!ReadConstants(call, 0, &found.constants[0]) || !ReadConstants(call, 1, &found.constants[1]))
      return std::nullopt;
   return found.canvas && found.target ? std::optional(found) : std::nullopt;
}

// The final pass of Luma's: from `canvas` to `target`, without the UI if `ui` is null
bool DrawFinal(const Call& call, std::string_view name, const FinalCall& final_pass, const Image& canvas, const Image& ui, const Image& target)
{
   const std::array<Image, 4> sources = {Image(), Image(), canvas, ui}; // The game's bindings
   return DrawPass(call, {.name = name, .pixel_shader = "DOOM_Final_PS"_h, .compute_shader = "DOOM_Final_CS"_h, .inputs = {.sources = sources, .constants = std::as_bytes(std::span(final_pass.constants)), .linear_first = true}, .targets = {target}, .size = GetSize2D(target)});
}

// The final pass from Luma's canvas in the game's place. The game's own shader only ever reads the game's image, so whatever is missing it
// shows this frame's.
CanvasFallback DrawFinalFromCanvas(const Call& call, const FinalCall& final_pass, const std::optional<Doom::ImageTwin>& drawn, Image* canvas)
{
   Image texture;
   for (const uint64_t name : {"doom_canvas"_h, "doom_smaa"_h})
   {
      const Image image = FindLumaImage(call, name);
      if (image && Doom::IsTwinOf(drawn, GetTwin(call, image, final_pass.canvas)))
         texture = image;
   }
   if (!texture)
      return CanvasFallback::OtherImage;
   // The pass covers its whole target
   const Math::uint2 target_size = GetSize2D(final_pass.target);
   const Math::float4& size = final_pass.constants[0][0];
   if (!final_pass.ui || size.x != float(target_size.x) || size.y != float(target_size.y))
      return CanvasFallback::Inputs;
   if (!DrawFinal(call, "DOOM Final", final_pass, texture, final_pass.ui, final_pass.target))
      return CanvasFallback::Failed;
   *canvas = texture;
   return CanvasFallback::None;
}

// The final pass again without the UI, for frame generation: Core brings it to the display as the game's image. From the canvas that the
// presented image is drawn from.
void DrawHudless(const Call& call, const FinalCall& final_pass, const Image& canvas)
{
   // In the target's format, whose steps the dither is for
   const auto hudless = GetTexture(call.device, DB::Fg::HUDLESS, GetSize2D(final_pass.target), final_pass.target.format);
   if (hudless && DrawFinal(call, "DOOM Hudless", final_pass, canvas, {}, *hudless))
      DB::TagResource(call.command_buffer, DB::Fg::HUDLESS);
}

// Not at the TAA: the anti-aliasing modes without one leave Luma's scale too
void FollowEngineScale(const Call& call, bool uses_scene)
{
   auto& game = *call.device_data->game;
   const auto [fraction, bias, jitter_phases] = GetEngineScale();
   Resources::Samplers::SetLodBias(call.device, bias);
   // Not while this frame's present still needs the scene's size
   if (!uses_scene && !Doom::IsScaled({fraction.x, fraction.y, 1.f, 1.f}) && std::exchange(game.scaled, false))
      call.device_data->SetRenderResolution(call.device_data->GetResolutions().output);
}

// It draws in every frame but a video's, loading screens too: where a frame ends
DrawResult Final(const Call& call)
{
   auto& game = *call.device_data->game;
   const bool generates = std::exchange(game.generates, false);
   const std::optional<Doom::ImageTwin> drawn = std::exchange(game.canvas, std::nullopt);
   CanvasFallback fallback = std::exchange(game.canvas_fallback, CanvasFallback::NoTonemap);
   std::optional<FinalCall> final_pass = ((drawn || generates || full_images.used) ? FindFinalInputs(call) : std::nullopt);
   // The engine's own scale, which it still has for the scene
   const bool corrects = final_pass && Doom::IsScaled(final_pass->constants[1][0]) && IsFullImage(final_pass->canvas);
   if (corrects)
      Doom::MakeFullRange(&final_pass->constants);
   Image canvas = final_pass ? final_pass->canvas : Image();
   if (drawn)
      fallback = final_pass ? DrawFinalFromCanvas(call, *final_pass, drawn, &canvas) : CanvasFallback::Inputs;
   if (generates && final_pass)
      DrawHudless(call, *final_pass, canvas);
   game.last_canvas_fallback = fallback;
   game.last_scene_fallback = std::exchange(game.scene, {}).fallback;
   game.canvases += fallback == CanvasFallback::None;
   game.upscaled_previous = std::exchange(game.upscaled, false);
   game.last_scene = std::exchange(game.has_scene, false);
   game.last_taa = std::exchange(game.has_taa, false);
   const bool has_ssdo = std::exchange(game.has_ssdo, false);
   ambient_occlusion.has_ssdo = has_ssdo;
   if (!has_ssdo)
      game.occlusion_history.Drop();
   game.velocity = {};
   FollowEngineScale(call, game.upscaled_previous || generates);
   if (fallback == CanvasFallback::None)
      return DrawResult::Replaced;
   if (!corrects)
      return DrawResult::None;
   const std::array<Draw::Vulkan::BindingOverride, 2> overrides = {{{.binding = 0, .constants = std::as_bytes(std::span(final_pass->constants[0]))}, {.binding = 1, .constants = std::as_bytes(std::span(final_pass->constants[1]))}}};
   if (Draw::Vulkan::DrawOriginal(call, overrides))
      return DrawResult::Replaced;
   if (Settings::IsEnabled()) // As the motion blur
      RefuseScale(ScaleRefusal::Bindings, "the final pass");
   return DrawResult::None;
}

// The UI over the last frame's image, which was the output's size though the engine says it's scaled
template <uint32_t image_binding>
DrawResult LastImageUI(const Call& call)
{
   constexpr uint32_t SCALE = 2;
   Math::float4 scale;
   if (!full_images.used || !IsFullImage(FindImage(call, image_binding)) || !ReadConstants(call, SCALE, &scale) || !Doom::IsScaled(scale))
      return DrawResult::None;
   constexpr Math::float4 FULL = {1.f, 1.f, 1.f, 1.f};
   const Draw::Vulkan::BindingOverride change = {.binding = SCALE, .constants = std::as_bytes(std::span(&FULL, 1))};
   return Draw::Vulkan::DrawOriginal(call, {&change, 1}) ? DrawResult::Replaced : DrawResult::None;
}

// As the UI, but the engine's scale is in its texture coordinates. The game copies other images with this shader too, whose alpha is real. Its
// R11G11B10_FLOAT ones had none, and upgraded to 16 bit they have what the passes before left there: Luma's shader writes 1 for them.
DrawResult LastImageWipe(const Call& call)
{
   constexpr uint32_t TRANSFORM = 0, IMAGE = 1;
   const Image image = FindImage(call, IMAGE);
   const auto tracked = FindTracked(call, image);
   // The second row is Luma's shader's own, so each draw needs one
   std::array<Math::float4, 2> constants = {};
   if (ReadConstants(call, TRANSFORM, &constants[0]))
   {
      const std::optional<Math::float4> full = full_images.used && IsFullImage(image) ? Doom::FindFullRangeTransform(constants[0], GetSize2D(image)) : std::nullopt;
      constants[0] = full.value_or(constants[0]);
      constants[1].x = tracked && tracked->game_format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ? 1.f : 0.f;
      const Draw::Vulkan::BindingOverride change = {.binding = TRANSFORM, .constants = std::as_bytes(std::span(constants))};
      if (Draw::Vulkan::DrawOriginal(call, {&change, 1}))
      {
#if DEVELOPMENT
         corrected_wipes += full.has_value();
#endif
         return DrawResult::Replaced;
      }
#if DEVELOPMENT
      if (full)
         ReportScale(call.hashes[size_t(ShaderStage::Pixel)], Doom::ScaleError::FullImage);
#endif
   }
   // It stays until the game binds a pipeline. The next draws can still change its constants.
   Shaders::Variants::UseOriginal(call.command_buffer, ShaderStage::Pixel);
   return DrawResult::None;
}

// ---- Videos ----

// The luma planes of the ones in full range. The engine asks for a video's frame before it draws it, maybe on another thread.
struct
{
   std::mutex mutex;
   Doom::ImageSet<32> full_range; // Two of each video
   safetyhook::InlineHook get_frame;
} videos;

void* OnVideoFrame(std::byte* video, std::byte* frame, uint32_t time)
{
   void* const result = videos.get_frame.call<void*>(video, frame, time);
   if (const std::optional<Doom::VideoFrame> read = Doom::ReadVideoFrame(video, frame))
   {
      std::scoped_lock lock(videos.mutex);
      videos.full_range.Set(read->luma_plane, read->full_range);
   }
   return result;
}

bool IsFullRangeVideo(const Call& call)
{
   constexpr uint32_t LUMA_PLANE = 2;
   const uint64_t plane = GetHandle(FindImage(call, LUMA_PLANE));
   std::scoped_lock lock(videos.mutex);
   return videos.full_range.Has(plane);
}

constexpr uint32_t VIDEO_CONSTANTS = 1;

// With Luma's marks in the game's constants, which the game's shader ignores. Where they can't be changed Luma's shader takes the video for a fullscreen one
// or one in full range: the wrong levels, but for that draw only and never negative. The game's shader would stay for the next ones, and writes negative
// colors, which the 16 bit scene keeps.
DrawResult DrawVideo(const Call& call, std::span<const std::byte> constants)
{
   const Draw::Vulkan::BindingOverride change = {.binding = VIDEO_CONSTANTS, .constants = constants};
   return Draw::Vulkan::DrawOriginal(call, {&change, 1}) ? DrawResult::Replaced : DrawResult::None;
}

// Those in limited range, and those of which it isn't known, are decoded as the game does
DrawResult VideoBlend(const Call& call)
{
   if (IsFullRangeVideo(call))
      return DrawResult::None;
   Math::float4 constants;
   if (!ReadConstants(call, VIDEO_CONSTANTS, &constants))
      return DrawResult::None;
   if (std::ranges::contains(VIDEO_ADDITIVE, call.hashes[size_t(ShaderStage::Pixel)]))
      constants.w = -1.f; // The game's shader doesn't read it
   else if (const std::optional<Math::float4> marked = Doom::MarkLimitedRange(constants))
      constants = *marked;
   else
      return DrawResult::None; // Black in either range
   return DrawVideo(call, std::as_bytes(std::span(&constants, 1)));
}

// The fullscreen ones are all in full range. Video AutoHDR is for them alone, onto the swapchain: the UI's target is 8 bit, and the tonemap maps the
// ones in the world.
DrawResult Video(const Call& call)
{
   const auto target = FindTracked(call, DB::Vulkan::FindBoundTarget(call.command_buffer, 0));
   if (target && target->swapchain != VK_NULL_HANDLE)
      return DrawResult::None;
   std::array<Math::float4, 2> constants;
   if (!ReadConstants(call, VIDEO_CONSTANTS, &constants))
      return DrawResult::None;
   constants[0].y = IsFullRangeVideo(call) ? -1.f : -2.f; // For our shader: not fullscreen, and its range
   return DrawVideo(call, std::as_bytes(std::span(constants)));
}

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

constexpr std::array<std::string_view, size_t(Doom::AmbientOcclusion::Count)> AMBIENT_OCCLUSION_LABELS = {"Vanilla", "XeGTAO", "GT-VBAO"};
#if DEVELOPMENT
constexpr std::array<std::string_view, 5> AO_QUALITY_LABELS = {"Low", "Medium", "High", "Very High", "Ultra"};
#endif

// From the grade on, all read by the two replaced passes ("Includes/TonemapPass.hlsl", "Includes/FinalPass.hlsl")
const Setting SETTINGS[] = {
   {
      .key = "RenderScale",
      .label = "Render Scale (%)",
      .tooltip = "The resolution the game renders at, upscaled by DLSS/FSR/XeSS or Luma TAA. Replaces Resolution Scale while they run.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 1.f,
      .range = Range{Doom::MIN_RENDER_SCALE, 1.f},
      .format = FormatPercent,
      .source = Binding{&RenderScale},
   },
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces SMAA with Luma's own (sharper, more complete edges; requires Anti-Aliasing set to SMAA or SMAA (1TX) in the video settings; not used with DLSS/FSR/XeSS or Luma TAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .source = Binding{&SmaaEnable},
      .live = true,
   },
   {
      .key = "RCASSharpness",
      .label = "RCAS Sharpness",
      .tooltip = "Sharpening applied on top of DLSS/FSR/XeSS, Luma TAA or Luma's SMAA (0 = off). Replaces the Sharpening video setting, which has no effect.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&RcasSharpness},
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
      .key = "AmbientOcclusion",
      .label = "Ambient Occlusion",
      .tooltip = "Replaces Directional Occlusion with XeGTAO or GT-VBAO (cleaner; GT-VBAO has less dark halo around thin objects). Requires Directional Occlusion Quality enabled in the video settings.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = int32_t(Doom::AmbientOcclusion::XeGTAO),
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
      .key = "AOArmsRadius",
      .label = "Arms Radius",
      .tooltip = "The same on the first person arms and weapon. Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.1f, 4.f},
      .format = "%.2f",
      .source = Binding{&AoScale.arms_radius},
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
   {
      .key = "AOQuality",
      .label = "Quality",
      .tooltip = "How many directions each pixel samples. Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = int32_t(Doom::AO_QUALITY),
      .enum_labels = AO_QUALITY_LABELS,
      .source = Binding{&AoQuality},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "AODenoisePasses",
      .label = "Denoise Passes",
      .tooltip = "Spatial filter passes. Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = int32_t(Doom::AO_DENOISE_PASSES),
      .range = Range{1, 4},
      .source = Binding{&AoDenoisePasses},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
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
#if DEVELOPMENT
   {
      .key = "SceneColor16",
      .label = "16 Bit Scene",
      .tooltip = "The upscaler's image goes through the motion blur to the tonemap in 16 bit float. Off: in the game's own images. Not saved.",
      .category = "Effects",
      .game_table = "Effects",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&SceneColor16},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "TonemapCanvas16",
      .label = "16 Bit Canvas",
      .tooltip = "The tonemapped image goes to the final pass in 16 bit float. Off: in the game's own image. Not saved.",
      .category = "Effects",
      .game_table = "Effects",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&TonemapCanvas16},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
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

std::optional<std::string> SharpnessDisabled()
{
   return SR::IsActive() || SmaaEnable != 0 ? std::optional<std::string>() : "Enable Super Resolution or SMAA first.";
}

std::optional<std::string> RenderScaleDisabled()
{
   if (scaling.refusal != ScaleRefusal::None)
      return "Not available with this version of the game.";
   return SR::IsActive() ? std::optional<std::string>() : "Enable Super Resolution first.";
}

std::optional<std::string> VideoBoostDisabled()
{
   return Settings::Get<bool>("VideoAutoHDREnable") ? std::optional<std::string>() : "Enable Video AutoHDR first.";
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "doom_render_scale", .setting = "RenderScale", .check = RenderScaleDisabled},
   {.id = "doom_sharpness", .setting = "RCASSharpness", .check = SharpnessDisabled},
   {.id = "doom_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
};

void DrawSettings(DeviceData& data)
{
   const auto& game = *data.game;
   if (!game.last_scene)
      return;
   const Fallback fallback = game.fallback;
   const bool upscales = SR::IsActive(), generates = FG::ShouldGenerate();
   if (upscales && RenderScale < 1.f && scaling.refusal != ScaleRefusal::None)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "Render Scale doesn't work with this version of the game and stays at 100%.");
   if (upscales && (!game.last_taa || fallback == Fallback::NoJitter))
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "DLSS, FSR, XeSS and Luma TAA need Anti-Aliasing set to TSSAA (8TX) in the video settings.");
   else if (upscales && fallback == Fallback::ResolutionScale)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "DLSS, FSR, XeSS and Luma TAA need Resolution Scale at 100% in the video settings. Use Luma's Render Scale instead.");
   if (generates && !game.last_taa)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "Frame Generation needs Anti-Aliasing set to TSSAA (8TX), or another mode with TAA, in the video settings.");
   else if (generates && fallback == Fallback::ResolutionScale)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "Frame Generation needs Resolution Scale at 100% in the video settings.");
   if (AmbientOcclusion != int32_t(Doom::AmbientOcclusion::Vanilla) && !ambient_occlusion.has_ssdo)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "XeGTAO and GT-VBAO need Directional Occlusion Quality enabled in the video settings.");
}

// Core's own would be the upscalers' at 100% too: -1
void OnInitDevice(DeviceData& data)
{
   Resources::Samplers::SetLodBias(data.device, 0.f);
}

void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   // LumaSettings is written on the presenting thread only, the tonemap can be recorded on another. Core publishes it at the end of the present.
   cb_luma_global_settings.GameSettings.PackedCanvas = data.game->packed_canvas.load(std::memory_order_relaxed) ? 1.f : 0.f;
#if DEVELOPMENT
   if (first_turn.is_next.exchange(false))
      first_turn.present_ms = Effects::LowLatency::GetTimeMs();
   if (!Trace::DebugDraw::ShowMvView(MvDebugView))
      Settings::Set("mv_debug_view", Trace::DebugDraw::MV_VIEW_OFF);
#endif
}

#if DEVELOPMENT
void DrawDevelopment(DeviceData& data)
{
   const auto& game = *data.game;
   const Camera camera = data.GetFrameInfo().camera;
   constexpr float DEGREES = 57.29578f;
   UI::Widgets::Property("Last frame", std::format("scene {}, TAA pass {}, the game's TAA because of: {}", game.last_scene.load(), game.last_taa.load(), FALLBACK_NAMES[size_t(game.fallback.load())]));
   UI::Widgets::Property("Camera", std::format("phase {}, jitter {:.4f} {:.4f} px, vertical FOV {:.1f}, near {:.4f} m, far {:.0f} m", game.last_phase.load(), camera.jitter_pixels.x, camera.jitter_pixels.y, camera.vert_fov * DEGREES, camera.near_plane, camera.far_plane));
   const Math::uint2 render_size = scaling.render_size, output_size = scaling.output_size;
   const EngineScale scale = GetEngineScale();
   UI::Widgets::Property("Render scale", std::format("{}x{} to {}x{}, {} jitter phases, mip bias {:.2f}, refused because of: {}", render_size.x, render_size.y, output_size.x, output_size.y, scale.jitter_phases, scale.bias, SCALE_REFUSAL_NAMES[size_t(scaling.refusal.load())]));
   UI::Widgets::Property("Render scale trap", std::format("{} draws that it breaks, by shader and reason (see the log)", trapped_draws.load()));
   UI::Widgets::Property("Resets", std::format("{}", game.resets.load()));
   UI::Widgets::Property("16 bit scene", std::format("{} tonemaps, the game's in the last one because of: {}", game.scenes.load(), Doom::SCENE_FALLBACK_NAMES[size_t(game.last_scene_fallback.load())]));
   UI::Widgets::Property("16 bit canvas", std::format("{} final passes, the game's in the last one because of: {}", game.canvases.load(), CANVAS_FALLBACK_NAMES[size_t(game.last_canvas_fallback.load())]));
   UI::Widgets::Property("SMAA", std::format("{} frames, {} with predication", game.smaa_frames.load(), game.smaa_predicated.load()));
   UI::Widgets::Property("Ambient occlusion", std::format("SSDO pass {}, velocity {}, {} restarts of its history, falls back because of: {}", ambient_occlusion.has_ssdo.load(), ambient_occlusion.has_velocity.load(), ambient_occlusion.restarts.load(), Doom::AO_FALLBACK_NAMES[size_t(ambient_occlusion.fallback.load())]));
   UI::Widgets::Property("Paused", IsPaused() ? "yes: no frames are generated" : "no");
}

void RegisterDevValues()
{
   Trace::RegisterValue("latency.turn_present_ms", [] { return first_turn.present_ms.load(); });
   Trace::RegisterValue("scale.render_width", [] { return double(scaling.render_size.load().x); });
   Trace::RegisterValue("scale.render_height", [] { return double(scaling.render_size.load().y); });
   Trace::RegisterValue("scale.output_width", [] { return double(scaling.output_size.load().x); });
   Trace::RegisterValue("scale.output_height", [] { return double(scaling.output_size.load().y); });
   Trace::RegisterValue("scale.corrected_wipes", [] { return double(corrected_wipes); });
   Trace::RegisterValue("scale.jitter_phases", [] { return double(GetEngineScale().jitter_phases); });
   Trace::RegisterValue("scale.mip_bias", [] { return double(GetEngineScale().bias); });
   Trace::RegisterValue("scale.refusal", [] { return double(scaling.refusal.load()); }); // ScaleRefusal
   Trace::RegisterCounter("scale.trapped_draws", &trapped_draws);
   Trace::RegisterValue("ao.has_ssdo", [] { return double(ambient_occlusion.has_ssdo); });
   Trace::RegisterValue("ao.has_velocity", [] { return double(ambient_occlusion.has_velocity); });
   Trace::RegisterCounter("ao.restarts", &ambient_occlusion.restarts);
   Trace::RegisterValue("ao.fallback", [] { return double(ambient_occlusion.fallback.load()); }); // Doom::AoFallback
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

// Before the engine's own code runs. Without it everything but Render Scale works.
void InstallEngine()
{
   const std::expected<Doom::Engine, std::string_view> engine = Doom::FindEngine();
   if (!engine)
      return RefuseScale(ScaleRefusal::Engine, engine.error());
   scaling.engine = *engine;
   if (Doom::Install(*engine, OnEngineFrame))
      return;
   scaling.engine.reset(); // Nothing tells which post process is asynchronous then
   RefuseScale(ScaleRefusal::Engine, "it can't be patched");
}

void InstallVideos()
{
   if (std::byte* const get_frame = Doom::FindGetVideoFrame())
   {
      if (auto hook = safetyhook::InlineHook::create(get_frame, &OnVideoFrame, safetyhook::InlineHook::StartDisabled))
      {
         videos.get_frame = std::move(*hook);
         if (videos.get_frame.enable())
            return;
      }
   }
   Log::Warning("DOOM: the videos in the UI and in the world keep the game's decoding, their range isn't known");
}

// The scene's R11G11B10_FLOAT kept no negative values. NaN gives 0 too: in the scene it would spread through the TAA's history and the bloom.
std::optional<std::vector<uint8_t>> PatchScene(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t>)
{
   if (stage != ShaderStage::Pixel || !Doom::DrawsToScene(hash))
      return std::nullopt;
   using Shaders::Patching::OutputClamp;
   std::optional<std::vector<uint8_t>> floored = Shaders::Patching::ClampOutput0(code, OutputClamp::Floor);
   if (floored && Doom::LimitsAlpha(hash))
   {
      if (auto limited = Shaders::Patching::ClampOutput0(*floored, OutputClamp::Saturate, 0x8))
         return limited;
   }
   return floored;
}
} // namespace

void Luma::Game::Init()
{
   SetInfo(Info{
      .name = "DOOM 2016",
      .version = "2.0.0",
      .description = DESCRIPTION,
      .credits = CREDITS,
      .links = LINKS,
      .state = DevelopmentState::Playable,
   });

   InstallEngine();
   std::byte* const frame_start = Doom::FindFrameStart();
   if (!frame_start || !Doom::InstallFrameStart(frame_start, OnFrameStart))
      Log::Warning("DOOM: the start of the game's frame wasn't found in this build, Low Latency and the frame rate limits wait after the input is read");
   if (!Doom::LimitLockedPages())
      Log::Warning("DOOM: the engine's list of texture pages isn't limited, it can crash the game at high resolutions");
   if (!Doom::FixFlareVisibility())
      Log::Warning("DOOM: the lens flares' visibility isn't corrected, half hidden ones are too bright below 100% scale");
   pause_location = Doom::FindPause();
   if (!pause_location.game)
      Log::Warning("DOOM: the game's pause wasn't found in this build, frames are generated in the pause menu too");
   InstallVideos();
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);

   // The scene, its history, the reflections, the bloom, the particles' light and the canvas
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R11G11B10_FLOAT}, .size_filters = Resources::Upgrade::SizeFilters::All});

   using Define = std::pair<std::string_view, std::string_view>;
   static constexpr Define PIXEL[] = {{"COMPUTE", "0"}}, COMPUTE[] = {{"COMPUTE", "1"}};
   static constexpr Define HIGH[] = {{"SAMPLES", "12"}}, MEDIUM[] = {{"SAMPLES", "8"}}, LOW[] = {{"SAMPLES", "4"}};
   constexpr Shaders::Files::CustomShader CUSTOM_SHADERS[] = {
      {.name = "DOOM_Tonemap_PS", .file = "Luma_DOOM_Tonemap.hlsl", .target = "ps_5_0", .defines = PIXEL},
      {.name = "DOOM_TonemapDither_PS", .file = "Luma_DOOM_Tonemap.hlsl", .target = "ps_5_0", .entry = "dither_ps", .defines = PIXEL},
      {.name = "DOOM_Tonemap_CS", .file = "Luma_DOOM_Tonemap.hlsl", .target = "cs_5_0", .defines = COMPUTE},
      {.name = "DOOM_Final_PS", .file = "Luma_DOOM_Final.hlsl", .target = "ps_5_0", .defines = PIXEL},
      {.name = "DOOM_Final_CS", .file = "Luma_DOOM_Final.hlsl", .target = "cs_5_0", .defines = COMPUTE},
      {.name = "DOOM_SRInputs_PS", .file = "Luma_DOOM_SRInputs.hlsl", .target = "ps_5_0", .entry = "inputs_ps"},
      {.name = "DOOM_SRInputs_CS", .file = "Luma_DOOM_SRInputs.hlsl", .target = "cs_5_0", .entry = "inputs_cs"},
      {.name = "DOOM_SRScaled_PS", .file = "Luma_DOOM_SRInputs.hlsl", .target = "ps_5_0", .entry = "scaled_ps"},
      {.name = "DOOM_SRScaled_CS", .file = "Luma_DOOM_SRInputs.hlsl", .target = "cs_5_0", .entry = "scaled_cs"},
      {.name = "DOOM_SRBlur_PS", .file = "Luma_DOOM_SRInputs.hlsl", .target = "ps_5_0", .entry = "blur_ps"},
      {.name = "DOOM_SRBlur_CS", .file = "Luma_DOOM_SRInputs.hlsl", .target = "cs_5_0", .entry = "blur_cs"},
      {.name = "DOOM_SRTiles_CS", .file = "Luma_DOOM_SRInputs.hlsl", .target = "cs_5_0", .entry = "tiles_cs"},
      {.name = "DOOM_Upscaled_PS", .file = "Luma_DOOM_Upscaled.hlsl", .target = "ps_5_0", .entry = "upscaled_ps"},
      {.name = "DOOM_Upscaled_CS", .file = "Luma_DOOM_Upscaled.hlsl", .target = "cs_5_0", .entry = "upscaled_cs"},
      {.name = "DOOM_Native_PS", .file = "Luma_DOOM_Upscaled.hlsl", .target = "ps_5_0", .entry = "native_ps"},
      {.name = "DOOM_Native_CS", .file = "Luma_DOOM_Upscaled.hlsl", .target = "cs_5_0", .entry = "native_cs"},
      {.name = "DOOM_UpscaledHistory_PS", .file = "Luma_DOOM_Upscaled.hlsl", .target = "ps_5_0", .entry = "history_ps"},
      {.name = "DOOM_UpscaledHistory_CS", .file = "Luma_DOOM_Upscaled.hlsl", .target = "cs_5_0", .entry = "history_cs"},
      {.name = "DOOM_SRMask_PS", .file = "Luma_DOOM_SRInputs.hlsl", .target = "ps_5_0", .entry = "mask_ps"},
      {.name = "DOOM_SRMask_CS", .file = "Luma_DOOM_SRInputs.hlsl", .target = "cs_5_0", .entry = "mask_cs"},
      {.name = "DOOM_MotionBlurHigh_PS", .file = "Luma_DOOM_MotionBlur.hlsl", .target = "ps_5_0", .entry = "blur_ps", .defines = HIGH},
      {.name = "DOOM_MotionBlurMedium_PS", .file = "Luma_DOOM_MotionBlur.hlsl", .target = "ps_5_0", .entry = "blur_ps", .defines = MEDIUM},
      {.name = "DOOM_MotionBlurLow_PS", .file = "Luma_DOOM_MotionBlur.hlsl", .target = "ps_5_0", .entry = "blur_ps", .defines = LOW},
      {.name = "DOOM_MotionBlurHigh_CS", .file = "Luma_DOOM_MotionBlur.hlsl", .target = "cs_5_0", .entry = "blur_cs", .defines = HIGH},
      {.name = "DOOM_MotionBlurMedium_CS", .file = "Luma_DOOM_MotionBlur.hlsl", .target = "cs_5_0", .entry = "blur_cs", .defines = MEDIUM},
      {.name = "DOOM_MotionBlurLow_CS", .file = "Luma_DOOM_MotionBlur.hlsl", .target = "cs_5_0", .entry = "blur_cs", .defines = LOW},
      {.name = "DOOM_AOInputs_CS", .file = "Luma_DOOM_AO.hlsl", .target = "cs_5_0", .entry = "inputs_cs"},
      {.name = "DOOM_AOApply_CS", .file = "Luma_DOOM_AO.hlsl", .target = "cs_5_0", .entry = "apply_cs"},
      {.name = "DOOM_AOHalf_PS", .file = "Luma_DOOM_AO.hlsl", .target = "ps_5_0", .entry = "half_ps"},
      {.name = "DOOM_AOHalf_CS", .file = "Luma_DOOM_AO.hlsl", .target = "cs_5_0", .entry = "half_cs"},
   };
   for (const auto& shader : CUSTOM_SHADERS)
      Shaders::Files::AddCustom(shader);
   // Each is written again in every frame that reads it, or in the one before
   for (const auto name : {"doom_motion_vectors", "doom_depth", "doom_reactive", "doom_reactivity_even", "doom_reactivity_odd", "doom_scene_copy", "doom_output", "doom_canvas", "doom_smaa", "doom_smaa_predication", "doom_upscaled", "doom_velocity_depth", "doom_velocity_tiles", "doom_ao_depth", "doom_ao_normals", "doom_ao_motion", "doom_ao_occlusion", "doom_ao"})
      DB::RegisterRuntimeTexture(name, DB::Invalidation::SwapchainResize | DB::Invalidation::RenderResolutionChange | DB::Invalidation::Idle);
   // The last frame's, whatever its size was
   DB::RegisterRuntimeTexture("doom_exposure", DB::Invalidation::SwapchainResize | DB::Invalidation::Idle);

   Effects::SMAA::SetFeatures({.morphological_edges = true, .edgeness_predication = true});
   SetOptions(Options{
      .smaa = true,
      .xegtao = true,
      // For Render Scale alone: sharper mips, and copies of the game's descriptor sets (Draw::Vulkan::DrawOriginal)
      .samplers = {.upgrade = true, .bias_only = true},
      .patching = {.patch_sync = PatchScene},
      // Its image is 8 bit
      .swapchain = {.upgrade_buffer = true},
      // The final pass writes the game's code values, for a 2.2 display. It has scaled the scene by game / UI paper white (UI draw type 2).
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = false},
      .fg = {.enable = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      // A message box would take the game's mouse, and Core's Vulkan backend still asserts where it has no implementation
      .notifications = {.silent_asserts = true},
      // The game creates a Vulkan 1.0 device with only the swapchain and dedicated allocation extensions
      .vulkan = {.upscalers = true},
      .supported_apis = {Api::Vulkan},
   });

   Events events = {.on_init_device = OnInitDevice, .on_present = OnPresent, .on_draw_settings = DrawSettings};
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
   RegisterDevValues();
#endif
   SetEvents(events);
   Vulkan::Events vulkan_events = {.on_shader_draw = {
                                      {TAA, Taa},
                                      {TAA_CS, Taa},
                                      {VELOCITY_TILES, VelocityTiles},
                                      {SSDO, Ssdo},
                                      {SSDO_CS, Ssdo},
                                      {SSDO_COMPOSITE, SsdoComposite},
                                      {SSDO_COMPOSITE_CS, SsdoComposite},
                                      {DEPTH_OF_FIELD, DepthOfField},
                                      {DEPTH_OF_FIELD_CS, DepthOfField},
                                      {TONEMAP, Tonemap},
                                      {TONEMAP_CS, Tonemap},
                                      {SMAA_EDGES, SmaaEdges},
                                      {SMAA_WEIGHTS, SmaaWeights},
                                      {SMAA_BLEND, SmaaBlend},
                                      {FINAL, Final},
                                      {FINAL_CS, Final},
                                      {MOTION_BLUR, MotionBlur},
                                      {GAUSSIAN_BLUR, GaussianBlur},
                                      {LAST_IMAGE_UI_3, LastImageUI<3>},
                                      {LAST_IMAGE_UI_4, LastImageUI<4>},
                                      {LAST_IMAGE_WIPE, LastImageWipe},
                                      {VIDEO, Video},
                                      {VIDEO_ADDITIVE, VideoBlend},
                                      {VIDEO_COLOR_BLEND, VideoBlend},
                                   }};
#if DEVELOPMENT
   vulkan_events.on_draw_or_dispatch = TrapOther;
#endif
   SetEvents(vulkan_events);

#if DEVELOPMENT
   static constexpr std::pair<std::string_view, std::span<const uint32_t>> NAMES[] = {
      {"TAA", TAA},
      {"TAA CS", TAA_CS},
      {"Velocity Tiles", VELOCITY_TILES},
      {"SSDO", SSDO},
      {"SSDO CS", SSDO_CS},
      {"SSDO Composite", SSDO_COMPOSITE},
      {"SSDO Composite CS", SSDO_COMPOSITE_CS},
      {"Depth of Field Downsample", DEPTH_OF_FIELD},
      {"Depth of Field Downsample CS", DEPTH_OF_FIELD_CS},
      {"Motion Blur", MOTION_BLUR},
      {"Gaussian Blur", GAUSSIAN_BLUR},
      {"Tonemap", TONEMAP},
      {"Tonemap CS", TONEMAP_CS},
      {"SMAA Edges", SMAA_EDGES},
      {"SMAA Weights", SMAA_WEIGHTS},
      {"SMAA Blend", SMAA_BLEND},
      {"Final", FINAL},
      {"Final CS", FINAL_CS},
      {"Video", VIDEO},
      {"Video Additive", VIDEO_ADDITIVE},
      {"Video Color Blend", VIDEO_COLOR_BLEND},
   };

   for (const auto& [name, hashes] : NAMES)
      Shaders::Database::SetDebugName(name, hashes);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
