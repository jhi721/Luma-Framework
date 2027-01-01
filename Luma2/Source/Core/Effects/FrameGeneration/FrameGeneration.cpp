#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Display/DisplayKeys.hpp"
#include "Display/Swapchain.hpp"
#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"
#include "Effects/FrameGeneration/FrameGenerationMigration.hpp"
#include "Game/GameRegistry.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <span>

#include "Compatibility/CompatibilityModule.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Settings/SettingsStorage.hpp"
#include "Utils/Debug.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace {
constexpr uint32_t VENDOR_AMD = 0x1002;
constexpr uint32_t VENDOR_INTEL = 0x8086;

constexpr std::array<std::string_view, size_t(Provider::Count)> PROVIDER_LABELS = {"Auto", "DLSS-G", "FSR FG", "XeSS-FG"};
constexpr std::array<std::string_view, 5> MULTIPLIER_LABELS = {"2x", "3x", "4x", "5x", "6x"};

// Each backend's debug views: its setting's options, and what they are
struct DebugViews
{
   Settings::Id<int32_t> setting;
   std::span<const std::string_view> labels;
   std::span<const DebugView> views;
};

constexpr std::array<std::string_view, 4> XESS_FG_DEBUG_VIEW_LABELS = {"Off", "Interpolated Only", "Tag Interpolated", "Failed Interpolations"};
constexpr std::array XESS_FG_DEBUG_VIEWS = {DebugView::Off, DebugView::GeneratedOnly, DebugView::TagGenerated, DebugView::ShowFailures};
constexpr std::array<std::string_view, 2> DLSS_G_DEBUG_VIEW_LABELS = {"Off", "Interpolated Only"};
constexpr std::array DLSS_G_DEBUG_VIEWS = {DebugView::Off, DebugView::GeneratedOnly};
constexpr std::array<std::string_view, 6> FSR_FG_DEBUG_VIEW_LABELS = {"Off", "Interpolated Only", "Debug View", "Tear Lines", "Reset Indicators", "Pacing Lines"};
constexpr std::array FSR_FG_DEBUG_VIEWS = {
   DebugView::Off, DebugView::GeneratedOnly, DebugView::Overlay, DebugView::TearLines, DebugView::ResetIndicators, DebugView::PacingLines};
static_assert(XESS_FG_DEBUG_VIEW_LABELS.size() == XESS_FG_DEBUG_VIEWS.size() && DLSS_G_DEBUG_VIEW_LABELS.size() == DLSS_G_DEBUG_VIEWS.size() &&
   FSR_FG_DEBUG_VIEW_LABELS.size() == FSR_FG_DEBUG_VIEWS.size());

constexpr std::optional<DebugViews> GetDebugViews(Type type)
{
   switch (type)
   {
   case Type::XeSSFG: return DebugViews{Effects::FG::Keys::FG_XESS_FG_DEBUG_VIEW, XESS_FG_DEBUG_VIEW_LABELS, XESS_FG_DEBUG_VIEWS};
   case Type::DlssG: return DebugViews{Effects::FG::Keys::FG_DLSS_G_DEBUG_VIEW, DLSS_G_DEBUG_VIEW_LABELS, DLSS_G_DEBUG_VIEWS};
   case Type::FsrFg: return DebugViews{Effects::FG::Keys::FG_FSR_FG_DEBUG_VIEW, FSR_FG_DEBUG_VIEW_LABELS, FSR_FG_DEBUG_VIEWS};
   case Type::Count: break;
   }
   return std::nullopt;
}

Options options;
std::mutex runtime_info_mutex;
RuntimeInfo runtime_info;
std::atomic<Provider> swapchain_provider = Provider::Count; // The choice when the game made its last swapchain with DXGI. Count: none yet.

// Only what the running backend can do; everything before it starts
std::optional<Capabilities> GetActiveCapabilities()
{
   const RuntimeInfo info = GetRuntimeInfo();
   return info.active_provider ? std::optional(info.capabilities) : std::nullopt;
}

// Also while the toggle is off
Provider GetPickedProvider()
{
   const uint32_t value = Settings::Get(Effects::FG::Keys::FG_PROVIDER);
   return value < uint32_t(Provider::Count) ? Provider(value) : Provider::Off;
}

// The game's DXGI swapchain only gets a provider as it's made
bool IsPickedAfterSwapchain()
{
   const Provider made_with = swapchain_provider;
   return IsSelected() && made_with != Provider::Count && made_with != GetProvider();
}

// The backends in this build
constexpr bool IsBuilt(Type type)
{
#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE
   return type == Type::DlssG || type == Type::FsrFg; // The helper's
#else
   switch (type)
   {
   case Type::DlssG:
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
      return true;
#else
      return false;
#endif
   case Type::XeSSFG:
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
      return true;
#else
      return false;
#endif
   case Type::FsrFg:
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
      return true;
#else
      return false;
#endif
   case Type::Count: return false;
   }
   return false;
#endif
}

// ---- Compatibility rules ----

// The real swapchain may be scRGB: no backend that can't present it runs or may start at the next swapchain creation
std::optional<Type> GetScRgbBlocker()
{
   // A running backend keeps the swapchain until the next start, whatever the user picks meanwhile
   if (const RuntimeInfo info = GetRuntimeInfo(); info.active_provider)
      return info.capabilities.supports_scrgb ? std::nullopt : info.active_provider;
   if (!IsSelected())
      return std::nullopt;
   for (const Type type : GetCandidates(GetProvider(), 0))
      if (IsBuilt(type))
         return type;
   return std::nullopt;
}

bool IsD3D11CompatibilityMode()
{
   return Game::Registry::HasSupportedApi({Api::D3D11}) && !Game::Registry::HasSupportedApi({Api::D3D12}) && Display::Swapchain::IsCompatibilityMode();
}

std::optional<std::string> GetCompatibilityModeReason()
{
   if (IsD3D11CompatibilityMode())
      return "Off in D3D11 when Compatibility Mode is enabled (Swapchain > Compatibility Mode)";
   return std::nullopt;
}

std::optional<std::string> GetOffReason()
{
   if (IsNeeded() && Compatibility::HasNativeFg())
      return "The game's frame generation is running";
   if (IsD3D11CompatibilityMode())
      return "Compatibility Mode is enabled for D3D11 (Swapchain > Compatibility Mode)";
   if (GetProvider() == Provider::Off)
      return "Frame generation is off";
   return std::nullopt;
}

std::optional<std::string> GetMultiplierReason(uint32_t generated_frames)
{
   const RuntimeInfo info = GetRuntimeInfo();
   if (!info.active_provider || info.capabilities.max_generated_frames >= generated_frames)
      return std::nullopt;
   return std::format("{} does up to {}x on this GPU", GetTypeName(*info.active_provider), info.capabilities.max_generated_frames + 1);
}

// scRGB output, while a backend that can't present it runs or may start
std::optional<std::string> GetScRgbOutputReason()
{
   const std::optional<Type> blocker = GetScRgbBlocker();
   if (!blocker)
      return std::nullopt;
   if (GetProvider() == Provider::Off)
      return std::format("{} can't present scRGB, and it runs until the game restarts", GetTypeName(*blocker));
   return std::format("{} can't present scRGB", GetTypeName(*blocker));
}

// A provider whose backends can't present the scRGB output picked (frame generation wins when both come from the file)
std::optional<std::string> GetScRgbReason(Provider provider)
{
   if (Settings::Get(Display::Keys::OUTPUT_MODE) != 2)
      return std::nullopt;
   for (const Type type : GetCandidates(provider, 0))
      if (IsBuilt(type))
         return std::format("Output Format is scRGB, which {} can't present: pick HDR10 first", GetTypeName(type));
   return std::nullopt;
}

// While it's off any provider can be picked, and the toggle waits for another output instead
std::optional<std::string> GetScRgbProviderReason(Provider provider)
{
   if (GetProvider() == Provider::Off || GetScRgbBlocker())
      return std::nullopt;
   return GetScRgbReason(provider);
}

// Never what turns it off, or on again while a backend has the swapchain
std::optional<std::string> GetScRgbToggleReason()
{
   if (GetProvider() != Provider::Off || GetRuntimeInfo().active_provider)
      return std::nullopt;
   return GetScRgbReason(GetPickedProvider());
}

constexpr std::array RULES = {
   Settings::Compatibility::Rule{
      .id = "fg.d3d11-compatibility-mode", .setting = Effects::FG::Keys::FG_ENABLED.key, .check = &GetCompatibilityModeReason},
   Settings::Compatibility::Rule{
      .id = "fg.provider-d3d11-compatibility-mode", .setting = Effects::FG::Keys::FG_PROVIDER.key, .check = &GetCompatibilityModeReason},
   Settings::Compatibility::Rule{.id = "fg.scrgb", .setting = Effects::FG::Keys::FG_ENABLED.key, .check = &GetScRgbToggleReason},
   Settings::Compatibility::Rule{.id = "fg.multiplier-off", .setting = Effects::FG::Keys::FG_MULTIPLIER.key, .check = &GetOffReason},
   Settings::Compatibility::Rule{.id = "fg.fps-limiter-off", .setting = Effects::FG::Keys::FG_FPS_LIMITER.key, .check = &GetOffReason},
   Settings::Compatibility::Rule{
      .id = "fg.multiplier-3x", .setting = Effects::FG::Keys::FG_MULTIPLIER.key, .option = 1, .check = [] { return GetMultiplierReason(2); }},
   Settings::Compatibility::Rule{
      .id = "fg.multiplier-4x", .setting = Effects::FG::Keys::FG_MULTIPLIER.key, .option = 2, .check = [] { return GetMultiplierReason(3); }},
   Settings::Compatibility::Rule{
      .id = "fg.multiplier-5x", .setting = Effects::FG::Keys::FG_MULTIPLIER.key, .option = 3, .check = [] { return GetMultiplierReason(4); }},
   Settings::Compatibility::Rule{
      .id = "fg.multiplier-6x", .setting = Effects::FG::Keys::FG_MULTIPLIER.key, .option = 4, .check = [] { return GetMultiplierReason(5); }},
   Settings::Compatibility::Rule{.id = "fg.scrgb-output", .setting = Display::Keys::OUTPUT_MODE.key, .option = 2, .check = &GetScRgbOutputReason, .fallback = 1},
#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE
   Settings::Compatibility::Rule{.id = "fg.xess-fg-32bit",
      .setting = Effects::FG::Keys::FG_PROVIDER.key,
      .option = int32_t(Provider::XeSSFG),
      .check = []() -> std::optional<std::string> { return "Not available in 32-bit games"; }},
#endif
   Settings::Compatibility::Rule{.id = "fg.xess-fg-scrgb",
      .setting = Effects::FG::Keys::FG_PROVIDER.key,
      .option = int32_t(Provider::XeSSFG),
      .check = [] { return GetScRgbProviderReason(Provider::XeSSFG); }},
   Settings::Compatibility::Rule{.id = "fg.dlss-g-scrgb",
      .setting = Effects::FG::Keys::FG_PROVIDER.key,
      .option = int32_t(Provider::DlssG),
      .check = [] { return GetScRgbProviderReason(Provider::DlssG); }},
   Settings::Compatibility::Rule{.id = "fg.fsr-fg-scrgb",
      .setting = Effects::FG::Keys::FG_PROVIDER.key,
      .option = int32_t(Provider::FsrFg),
      .check = [] { return GetScRgbProviderReason(Provider::FsrFg); }},
   Settings::Compatibility::Rule{.id = "fg.auto-scrgb",
      .setting = Effects::FG::Keys::FG_PROVIDER.key,
      .option = int32_t(Provider::Auto),
      .check = [] { return GetScRgbProviderReason(Provider::Auto); }},
   // The library draws them in its own composition, which Luma's replaces on Vulkan ("VulkanFfxFg.cpp")
   Settings::Compatibility::Rule{.id = "fg.fsr-fg-pacing-lines-vulkan",
      .setting = Effects::FG::Keys::FG_FSR_FG_DEBUG_VIEW.key,
      .option = int32_t(FSR_FG_DEBUG_VIEW_LABELS.size()) - 1,
      .check = []() -> std::optional<std::string> { return Game::Registry::HasSupportedApi({Api::Vulkan}) ? std::optional<std::string>("FSR FG doesn't draw them on Vulkan") : std::nullopt; }},
};
static_assert(FSR_FG_DEBUG_VIEWS.back() == DebugView::PacingLines); // fg.fsr-fg-pacing-lines-vulkan

// Of the toggle and the provider, the one changed since launch (Setting::requires_restart) while what is picked isn't running. Of both only the
// toggle: no provider runs until the restart, so none can be named.
bool NeedsRestart(const Settings::Setting& setting)
{
   const bool is_provider = setting.key == Effects::FG::Keys::FG_PROVIDER.key;
   const RuntimeInfo info = GetRuntimeInfo();
   // Off stops generation at once, and the provider picked meanwhile waits for the toggle
   if (info.deferred_to_native_fg || info.provider == Provider::Off)
      return false;
   // The toggle reaches a running backend at once
   if (info.active_provider)
      return is_provider && !MatchesSelection(*info.active_provider, info.provider);
   if (is_provider && Settings::GetLaunchValue(Effects::FG::Keys::FG_ENABLED.key) == Settings::Value(false))
      return false;
   return Settings::ChangedSinceLaunch(setting);
}

const std::array SETTINGS = {
   Settings::Setting{
      .key = Effects::FG::Keys::FG_ENABLED.key,
      .label = "Frame Generation",
      .tooltip = "Adds generated frames between the game's own, for smoother motion.\n"
                 "It turns off at once. It turns on at once too if the game was started with it on, else after restarting the game. "
                 "On DX11, the DX12 presenter and its copy stay active after turning it off until restart.",
      .section = Settings::Section::FrameGeneration,
      .default_value = false,
      .requires_restart = &NeedsRestart,
      .is_visible = &IsNeeded,
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_PROVIDER.key,
      .label = "Frame Generation Provider",
      .tooltip = "What generates the frames. Auto prefers the one made for your GPU. Switching providers requires restarting the game.",
      .section = Settings::Section::FrameGeneration,
      .default_value = int32_t(Provider::Auto),
      .enum_labels = PROVIDER_LABELS,
      .requires_restart = &NeedsRestart,
      .is_visible = &IsNeeded,
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_MULTIPLIER.key,
      .label = "Frame Multiplier",
      .tooltip = "Frames on screen per rendered frame.",
      .section = Settings::Section::FrameGeneration,
      .default_value = 0,
      .enum_labels = MULTIPLIER_LABELS,
      // Shown once the backend runs and can do more than 2x
      .is_visible = []() {
         const std::optional<Capabilities> capabilities = GetActiveCapabilities();
         return IsNeeded() && capabilities && capabilities->max_generated_frames > 1;
      },
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_FPS_LIMITER.key,
      .label = "Frame Generation FPS Limiter",
      .tooltip = "Keeps the FPS, with the generated frames, just below the display's refresh rate.\n"
                 "Other frame limiters (e.g. Display Commander or ReLimiter) may not count the generated frames, and let the FPS go up to twice "
                 "their limit or more.",
      .section = Settings::Section::FrameGeneration,
      .default_value = true,
      .is_visible = &IsNeeded,
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_FPS_LIMIT.key,
      .label = "Frame Generation FPS Limit",
      .tooltip = "Instead of the limiter's own limit, generated frames included. 0 for none, -1 for the limiter's.",
      .section = Settings::Section::FrameGeneration,
      .visibility = Settings::Visibility::Development,
      .default_value = -1,
      .range = Settings::Range{-1, 1000},
      .is_visible = &IsNeeded,
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_PACE_BY_INPUTS.key,
      .label = "Pace by Inputs Read",
      .tooltip = "DLSS-G on Vulkan: the game waits for DLSS-G to read a frame's inputs only before it writes them again, and before it starts another frame.\n"
                 "The driver's Reflex sleep is off meanwhile. Off: the old way, to compare. Other builds always have it on.",
      .section = Settings::Section::FrameGeneration,
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .is_visible = &IsNeeded,
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_XESS_FG_DEBUG_VIEW.key,
      .label = "XeSS-FG Debug View",
      .tooltip = "XeSS-FG's debug features: only its interpolated frames, a mark on them, or the frames whose interpolation failed.",
      .section = Settings::Section::FrameGeneration,
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = XESS_FG_DEBUG_VIEW_LABELS,
      .is_visible = []() { return IsNeeded() && GetRuntimeInfo().active_provider == Type::XeSSFG; },
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_DLSS_G_DEBUG_VIEW.key,
      .label = "DLSS-G Debug View",
      .tooltip = "DLSS-G's debug feature: only its interpolated frames are presented.",
      .section = Settings::Section::FrameGeneration,
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = DLSS_G_DEBUG_VIEW_LABELS,
      .is_visible = []() { return IsNeeded() && GetRuntimeInfo().active_provider == Type::DlssG; },
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_DLSS_G_RECOMPOSE_UI.key,
      .label = "DLSS-G Interpolates the UI Apart",
      .tooltip = "DLSS-G's User Interface Recomposition, in games that give it their UI or its alpha. Off: to compare. Other builds always have it on.",
      .section = Settings::Section::FrameGeneration,
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .is_visible = []() { return IsNeeded() && GetRuntimeInfo().active_provider == Type::DlssG; },
   },
   Settings::Setting{
      .key = Effects::FG::Keys::FG_FSR_FG_DEBUG_VIEW.key,
      .label = "FSR FG Debug View",
      .tooltip = "FSR FG's debug features: only its interpolated frames, its debug view (motion, disocclusion and inputs), or lines "
                 "drawn on the generated frames for tearing, resets and frame pacing.",
      .section = Settings::Section::FrameGeneration,
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = FSR_FG_DEBUG_VIEW_LABELS,
      .is_visible = []() { return IsNeeded() && GetRuntimeInfo().active_provider == Type::FsrFg; },
   },
};

void SynthesizePerspectiveProjection(float out_matrix[16], float vert_fov_rad, float aspect, float near_plane, float far_plane, bool inverted_depth)
{
   std::memset(out_matrix, 0, sizeof(float) * 16);
   const float fov = (vert_fov_rad > 0.01f && vert_fov_rad < 3.1f) ? vert_fov_rad : 1.04719755f; // 60 degrees
   const float safe_aspect = aspect > 0.01f ? aspect : (16.f / 9.f);
   const float n = std::max(near_plane, 0.001f);
   const float f = std::max(far_plane, n + 0.1f);
   const float y_scale = 1.f / std::tan(fov * 0.5f);
   const float x_scale = y_scale / safe_aspect;
   // Left-handed, row-major (clip = view * proj)
   out_matrix[0] = x_scale;
   out_matrix[5] = y_scale;
   out_matrix[11] = 1.f;
   if (inverted_depth)
   {
      out_matrix[10] = n / (n - f);
      out_matrix[14] = (f * n) / (f - n);
   }
   else
   {
      out_matrix[10] = f / (f - n);
      out_matrix[14] = (-n * f) / (f - n);
   }
}
} // namespace

void SetOptions(const Options& value)
{
   options = value;
}

const Options& GetOptions()
{
   return options;
}

void Register()
{
   Settings::Register(SETTINGS, Settings::Kind::Luma);
   Settings::Compatibility::Register(RULES);
   Settings::Storage::AddMigration(&MigrateSettings);
}

void RegisterResources()
{
   if (!options.enable || !Game::Registry::HasSupportedApi({Api::Vulkan}))
      return;
   Resources::Database::Register({.name_hash = Resources::Database::Fg::COMPOSED_HUDLESS,
      .name = "fg_composed_hudless",
      .kind = Resources::Database::Kind::RuntimeTexture,
      .owner = Resources::Database::Owner::Core,
      .invalidation = Resources::Database::Invalidation::SwapchainResize | Resources::Database::Invalidation::Idle});
}

bool IsNeeded()
{
   return options.enable;
}

bool IsSelected()
{
   if (IsD3D11CompatibilityMode())
      return false;
   return IsNeeded() && !Compatibility::HasNativeFg() && GetProvider() != Provider::Off;
}

void ReportMissingInputs([[maybe_unused]] bool has_depth, [[maybe_unused]] bool has_motion_vectors)
{
#if DEVELOPMENT
   static std::atomic<bool> reported = false;
   if ((has_depth && has_motion_vectors) || reported.exchange(true))
      return;
   const std::string_view missing = !has_depth && !has_motion_vectors ? "depth and motion vectors" : (!has_depth ? "depth" : "motion vectors");
   Log::Warning("FG: the game mod tagged no scene {} for frame generation, which generates frames without", missing);
   Notifications::Post(Notifications::Kind::Warning, std::format("Frame generation has no scene {}: tag it in the game mod", missing));
   ASSERT_ONCE_MSG(false, "frame generation is missing a required input");
#endif
}

bool ShouldGenerate()
{
   return IsSelected() && Settings::IsEnabled();
}

Provider GetProvider()
{
   return Settings::Get(Effects::FG::Keys::FG_ENABLED) ? GetPickedProvider() : Provider::Off;
}

bool IsRestartPending()
{
   return std::ranges::any_of(SETTINGS, &Settings::IsRestartPending) || (IsPickedAfterSwapchain() && !GetRuntimeInfo().active_provider);
}

void OnCreateSwapchain()
{
   swapchain_provider = GetProvider();
}

uint32_t GetRequestedGeneratedFrames()
{
   const uint32_t requested = std::clamp(Settings::Get(Effects::FG::Keys::FG_MULTIPLIER) + 1u, 1u, uint32_t(MULTIPLIER_LABELS.size()));
   const std::optional<Capabilities> capabilities = GetActiveCapabilities();
   return capabilities ? ClampGeneratedFrames(requested, *capabilities) : requested;
}

float GetFpsLimit(uint32_t refresh_rate)
{
#if DEVELOPMENT
   if (const int32_t limit = Settings::Get(Effects::FG::Keys::FG_FPS_LIMIT); limit >= 0)
      return float(limit);
#endif
   return Settings::Get(Effects::FG::Keys::FG_FPS_LIMITER) ? LowLatency::GetVrrFpsLimit(float(refresh_rate)) : 0.f;
}

DebugView GetDebugView([[maybe_unused]] Type type)
{
#if DEVELOPMENT
   const std::optional<DebugViews> views = GetDebugViews(type);
   if (!views)
      return DebugView::Off;
   const uint32_t value = Settings::Get(views->setting);
   return value < views->views.size() ? views->views[value] : DebugView::Off;
#else
   return DebugView::Off;
#endif
}

MotionConventions GetMotionConventions()
{
   const SR::Options& sr = SR::GetOptions();
   return {
      .inverted_depth = options.inverted_depth.value_or(sr.inverted_depth),
      .mvs_jittered = options.mvs_jittered.value_or(sr.mvs_jittered),
   };
}

bool MatchesSelection(Type active, Provider selected)
{
   switch (selected)
   {
   case Provider::Off: return false;
   case Provider::Auto: return true;
   case Provider::DlssG: return active == Type::DlssG;
   case Provider::XeSSFG: return active == Type::XeSSFG;
   case Provider::FsrFg: return active == Type::FsrFg;
   case Provider::Count: break;
   }
   return false;
}

std::vector<Type> GetCandidates(Provider provider, uint32_t vendor_id)
{
   switch (provider)
   {
   case Provider::Off: return {};
   case Provider::DlssG: return {Type::DlssG};
   case Provider::XeSSFG: return {Type::XeSSFG};
   case Provider::FsrFg: return {Type::FsrFg};
   case Provider::Auto:
      // The GPU vendor's own first
      if (vendor_id == VENDOR_AMD)
         return {Type::FsrFg, Type::XeSSFG, Type::DlssG};
      if (vendor_id == VENDOR_INTEL)
         return {Type::XeSSFG, Type::FsrFg, Type::DlssG};
      if (vendor_id == VENDOR_NVIDIA)
         return {Type::DlssG, Type::XeSSFG, Type::FsrFg};
      return {Type::XeSSFG, Type::FsrFg, Type::DlssG};
   case Provider::Count: break;
   }
   return {};
}

uint32_t ClampGeneratedFrames(uint32_t requested, const Capabilities& capabilities)
{
   return std::clamp(requested, 1u, std::max(1u, capabilities.max_generated_frames));
}

FrameConstants BuildFrameConstants(const Resolutions& resolutions, const Camera& camera, const Timing& timing, const MotionConventions& conventions)
{
   FrameConstants out;
   out.render_size = resolutions.render;
   out.output_size = resolutions.output;
   out.dynamic_resolution = resolutions.render_range.has_value();
   out.vert_fov = camera.vert_fov;
   out.near_plane = camera.near_plane;
   out.far_plane = camera.far_plane;
   out.jitter_x = camera.jitter_pixels.x;
   out.jitter_y = camera.jitter_pixels.y;
   out.mvs_scale = camera.mvs_scale;
   out.time_delta = timing.time_delta;
   out.frame_index = timing.frame_index;
   out.reset = camera.camera_cut;
   out.has_camera_matrices = camera.has_matrices;
   out.inverted_depth = conventions.inverted_depth;
   out.mvs_jittered = conventions.mvs_jittered;
   if (camera.has_matrices)
   {
      std::memcpy(out.world_to_view, camera.world_to_view, sizeof(out.world_to_view));
      std::memcpy(out.view_to_clip, camera.view_to_clip, sizeof(out.view_to_clip));
      std::memcpy(out.clip_to_prev_clip, camera.clip_to_prev_clip, sizeof(out.clip_to_prev_clip));
      std::memcpy(out.prev_clip_to_clip, camera.prev_clip_to_clip, sizeof(out.prev_clip_to_clip));
   }
   else
   {
      const float aspect = resolutions.render.y > 0 ? float(resolutions.render.x) / float(resolutions.render.y) : (16.f / 9.f);
      SynthesizePerspectiveProjection(out.view_to_clip, camera.vert_fov, aspect, camera.near_plane, camera.far_plane, conventions.inverted_depth);
   }
   return out;
}

RuntimeInfo GetBaseRuntimeInfo()
{
   return {
      .provider = GetProvider(),
      .deferred_to_native_fg = IsNeeded() && Compatibility::HasNativeFg(),
      .enabled = ShouldGenerate(),
      .requested_multiplier = GetRequestedGeneratedFrames() + 1,
   };
}

void PublishWithoutProvider(bool has_depth, bool has_motion_vectors)
{
   RuntimeInfo info = GetBaseRuntimeInfo();
   info.has_depth = has_depth;
   info.has_motion_vectors = has_motion_vectors;
   if (IsPickedAfterSwapchain())
      info.unavailable_reason = "It was picked after the game made its swapchain: it starts with the next one, or restart the game";
   PublishRuntimeInfo(info);
}

void PublishRuntimeInfo(const RuntimeInfo& info)
{
   std::scoped_lock lock(runtime_info_mutex);
   runtime_info = info;
}

RuntimeInfo GetRuntimeInfo()
{
   const Provider selected = GetProvider();
   std::scoped_lock lock(runtime_info_mutex);
   RuntimeInfo info = runtime_info;
   info.provider = selected;
   return info;
}
} // namespace FG
} // namespace Effects
} // namespace Luma
