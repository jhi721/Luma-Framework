#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Effects/SuperResolution/LumaTaa.hpp"
#include "Effects/SuperResolution/SuperResolutionKeys.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <format>
#include <mutex>
#include <string_view>

#include "Game/GameRegistry.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/Modules.hpp"
#if DEVELOPMENT
#include "Trace/FrameCapture.hpp"
#endif

namespace Luma {
namespace Effects {
namespace SR {
namespace {
Options options;
std::mutex runtime_info_mutex; // Never held with another
RuntimeInfo runtime_info;

constexpr std::array<std::string_view, size_t(Provider::Count)> PROVIDER_LABELS = {"Off", "Auto", "DLSS", "FSR 3", "FSR 4", "XeSS", "Luma TAA"};
// NGX's render presets in order: Default, E, F, J, K, L, M (NVSDK_NGX_DLSS_Hint_Render_Preset_*)
constexpr std::array<std::string_view, 7> DLSS_PRESET_LABELS = {"Default", "E (CNN)", "F (CNN)", "J", "K", "L", "M"};
constexpr std::array<uint32_t, 7> DLSS_PRESET_VALUES = {0u, 5u, 6u, 10u, 11u, 12u, 13u};
// NVSDK_NGX_RayReconstruction_Hint_Render_Preset_*. A to C were removed, those after F are the default one.
constexpr std::array<std::string_view, 4> RAY_RECONSTRUCTION_PRESET_LABELS = {"Default", "D", "E", "F"};
constexpr std::array<uint32_t, 4> RAY_RECONSTRUCTION_PRESET_VALUES = {0u, 4u, 5u, 6u};
constexpr std::array<std::string_view, 3> AUTO_EXPOSURE_LABELS = {"Default", "Force Off", "Force On"};
constexpr std::array<std::string_view, LumaTaa::QUALITY_COUNT> LUMA_TAA_QUALITY_LABELS = {"Low", "Medium", "High"};
} // namespace

float GetMipLODBias(float render_height, float output_height)
{
   if (render_height <= 0.f || output_height <= 0.f)
      return 0.f;
   return std::min(std::log2(render_height / output_height) - 1.f, 0.f);
}

std::array<bool, size_t(Provider::Count)> GetD3D11InteropRequirements()
{
   const auto info = GetRuntimeInfo();
   const Type automatic = GetAutoProvider(info.backends);
   const bool xess = info.backends[size_t(Type::XeSS)].requires_dx12_interop;
   std::array<bool, size_t(Provider::Count)> required = {};
   required[size_t(Provider::Fsr4)] = true;
   required[size_t(Provider::XeSS)] = xess;
   required[size_t(Provider::Auto)] = automatic == Type::Fsr4 || (automatic == Type::XeSS && xess);
   return required;
}

Selection GetSelection()
{
   return {.provider = GetProvider(),
      .dlss_preset = GetDlssRenderPreset(),
      .fsr4_model = Settings::Get(Effects::SR::Keys::SR_FSR4_MODEL),
      .luma_taa_quality = Settings::Get(Effects::SR::Keys::SR_LUMA_TAA_QUALITY),
      .auto_exposure = Settings::Get(Effects::SR::Keys::SR_AUTO_EXPOSURE),
      .ray_reconstruction = Settings::Get(Effects::SR::Keys::SR_RAY_RECONSTRUCTION),
      .ray_reconstruction_preset = Settings::Get(Effects::SR::Keys::SR_RAY_RECONSTRUCTION_PRESET)};
}

SettingsData BuildSettingsData(const Options& opts, const Resolutions& resolutions, const DrawOverrides& overrides)
{
   const Math::uint2 output = overrides.output_size.value_or(resolutions.output);
   const Math::uint2 render = overrides.render_size.value_or(resolutions.render);
   const RenderSizeRange range = resolutions.render_range.value_or(RenderSizeRange{render, render});
   SettingsData data;
   data.output_width = std::max(1u, output.x);
   data.output_height = std::max(1u, output.y);
   data.render_width = std::max(1u, range.min.x);
   data.render_height = std::max(1u, range.min.y);
   data.max_render_width = std::max(1u, range.max.x);
   data.max_render_height = std::max(1u, range.max.y);
   data.dynamic_resolution = resolutions.render_range.has_value();
   data.hdr = opts.hdr;
   data.inverted_depth = opts.inverted_depth;
   data.mvs_jittered = opts.mvs_jittered;
   data.auto_exposure = overrides.auto_exposure.value_or(opts.auto_exposure);
#if DEVELOPMENT
   const int32_t ae_override = Settings::Get(Effects::SR::Keys::SR_AUTO_EXPOSURE);
   if (ae_override == 1)
      data.auto_exposure = false;
   else if (ae_override == 2)
      data.auto_exposure = true;
#endif
   data.render_preset = GetDlssRenderPreset();
   data.firefly_swatter = opts.firefly_swatter;
   return data;
}

SettingsData BuildRayReconstructionSettings(SettingsData settings)
{
   const int32_t preset = Settings::Get(Effects::SR::Keys::SR_RAY_RECONSTRUCTION_PRESET);
   settings.ray_reconstruction = true;
   settings.ray_reconstruction_preset = preset >= 0 && size_t(preset) < RAY_RECONSTRUCTION_PRESET_VALUES.size() ? RAY_RECONSTRUCTION_PRESET_VALUES[size_t(preset)] : 0u;
   settings.auto_exposure = false;
   settings.render_preset = 0;
   settings.firefly_swatter = false;
   return settings;
}

DrawParams BuildDrawParams(const Resolutions& resolutions, const Camera& camera, const Timing& timing, const DrawOverrides& overrides)
{
   const Math::uint2 render = overrides.render_size.value_or(resolutions.render);
   DrawParams params;
   params.render_width = std::max(1u, render.x);
   params.render_height = std::max(1u, render.y);
   params.jitter_x = camera.jitter_pixels.x;
   params.jitter_y = camera.jitter_pixels.y;
   params.mvs_scale = camera.mvs_scale;
   params.vert_fov = camera.vert_fov;
   params.near_plane = camera.near_plane;
   params.far_plane = camera.far_plane;
   const float dev_pre_exposure = GetCustomPreExposure();
   params.pre_exposure = dev_pre_exposure > 0.f ? dev_pre_exposure : overrides.pre_exposure.value_or(camera.pre_exposure);
   params.time_delta = timing.time_delta;
   params.frame_index = timing.frame_index;
   params.reset = overrides.reset.value_or(camera.camera_cut);
   params.user_sharpness = overrides.user_sharpness.value_or(-1.f);
   params.fsr_velocity_factor = GetFsrVelocityFactor();
   params.debug_view = IsDebugViewEnabled();
   params.has_matrices = camera.has_matrices;
   params.world_to_view = std::to_array(camera.world_to_view);
   params.view_to_clip = std::to_array(camera.view_to_clip);
   return params;
}

void SetOptions(const Options& value)
{
   options = value;
   if (options.enable && options.luma_taa)
      LumaTaa::RegisterShaders();
}

const Options& GetOptions()
{
   return options;
}

namespace {
// Compatibility rules. Known once the device's backends have loaded.
std::optional<std::string> GetUnavailableReason(Type type)
{
   const RuntimeInfo info = GetRuntimeInfo();
   if (info.backends[size_t(type)].supported)
      return std::nullopt;
   if (const std::string& refusal = info.backends[size_t(type)].refusal; !refusal.empty())
      return std::format("Not available: {}", refusal);
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   if (type != Type::LumaTaa && System::Modules::IsWine())
      return "Needs Windows in a 32-bit game";
#endif
   switch (type)
   {
   case Type::Dlss: return std::format("Needs an NVIDIA GPU, and NGX (see {})", GetLogName(type));
   case Type::Fsr4: return std::format("Didn't load on this GPU (see {})", GetLogName(type));
   case Type::Fsr3:
   case Type::XeSS: return std::format("Didn't load (see {})", GetLogName(type));
   case Type::LumaTaa: return options.luma_taa ? "Didn't load (see Luma.log)" : "Not available in this game";
   case Type::None:
   case Type::Count: break;
   }
   return std::nullopt;
}

template <::FidelityFX::Fsr4Model model>
std::optional<std::string> GetFsr4ModelUnavailableReason()
{
   const uint32_t supported = GetRuntimeInfo().backends[size_t(Type::Fsr4)].fsr4_supported_models;
   return ::FidelityFX::SupportsFsr4Model(supported, model) ? std::nullopt : std::optional<std::string>("Unavailable on this GPU with the loaded FidelityFX runtime");
}

constexpr std::array RULES = {
   Settings::Compatibility::Rule{.id = "sr.auto-unavailable",
      .setting = Effects::SR::Keys::SR_PROVIDER.key,
      .option = int32_t(Provider::Auto),
      .check = []() -> std::optional<std::string> {
         if (GetAutoProvider(GetRuntimeInfo().backends) != Type::None)
            return std::nullopt;
         const std::string refusal = GetRefusal(GetRuntimeInfo());
         return refusal.empty() ? "No super resolution backend loaded here (see Luma.log)" : refusal;
      }},
   Settings::Compatibility::Rule{
      .id = "sr.dlss-unavailable", .setting = Effects::SR::Keys::SR_PROVIDER.key, .option = int32_t(Provider::Dlss), .check = [] { return GetUnavailableReason(Type::Dlss); }, .fallback = int32_t(Provider::Auto)},
   Settings::Compatibility::Rule{
      .id = "sr.fsr3-unavailable", .setting = Effects::SR::Keys::SR_PROVIDER.key, .option = int32_t(Provider::Fsr3), .check = [] { return GetUnavailableReason(Type::Fsr3); }, .fallback = int32_t(Provider::Auto)},
   Settings::Compatibility::Rule{
      .id = "sr.fsr4-unavailable", .setting = Effects::SR::Keys::SR_PROVIDER.key, .option = int32_t(Provider::Fsr4), .check = [] { return GetUnavailableReason(Type::Fsr4); }, .fallback = int32_t(Provider::Auto)},
   Settings::Compatibility::Rule{
      .id = "sr.xess-unavailable", .setting = Effects::SR::Keys::SR_PROVIDER.key, .option = int32_t(Provider::XeSS), .check = [] { return GetUnavailableReason(Type::XeSS); }, .fallback = int32_t(Provider::Auto)},
   Settings::Compatibility::Rule{
      .id = "sr.luma-taa-unavailable", .setting = Effects::SR::Keys::SR_PROVIDER.key, .option = int32_t(Provider::LumaTaa), .check = [] { return GetUnavailableReason(Type::LumaTaa); }, .fallback = int32_t(Provider::Auto)},
   Settings::Compatibility::Rule{.id = "sr.fsr4-fp8-unavailable",
      .setting = Effects::SR::Keys::SR_FSR4_MODEL.key,
      .option = int32_t(::FidelityFX::Fsr4Model::FP8),
      .check = &GetFsr4ModelUnavailableReason<::FidelityFX::Fsr4Model::FP8>,
      .fallback = int32_t(::FidelityFX::Fsr4Model::Auto)},
   Settings::Compatibility::Rule{.id = "sr.fsr4-int8-unavailable",
      .setting = Effects::SR::Keys::SR_FSR4_MODEL.key,
      .option = int32_t(::FidelityFX::Fsr4Model::Int8),
      .check = &GetFsr4ModelUnavailableReason<::FidelityFX::Fsr4Model::Int8>,
      .fallback = int32_t(::FidelityFX::Fsr4Model::Auto)},
   Settings::Compatibility::Rule{.id = "sr.fsr4-int8-rdna2-unavailable",
      .setting = Effects::SR::Keys::SR_FSR4_MODEL.key,
      .option = int32_t(::FidelityFX::Fsr4Model::Int8Rdna2),
      .check = &GetFsr4ModelUnavailableReason<::FidelityFX::Fsr4Model::Int8Rdna2>,
      .fallback = int32_t(::FidelityFX::Fsr4Model::Auto)},
   Settings::Compatibility::Rule{.id = "sr.fsr4-int8-lite-unavailable",
      .setting = Effects::SR::Keys::SR_FSR4_MODEL.key,
      .option = int32_t(::FidelityFX::Fsr4Model::Int8Lite),
      .check = &GetFsr4ModelUnavailableReason<::FidelityFX::Fsr4Model::Int8Lite>,
      .fallback = int32_t(::FidelityFX::Fsr4Model::Auto)},
};

// It runs, or would if it didn't refuse to: its settings may be why
bool IsWanted(Type type)
{
   const RuntimeInfo info = GetRuntimeInfo();
   return info.active_provider == type || (type != Type::None && GetProviderOrder(info.provider, info.backends)[0] == type);
}

// Not for what it refuses to draw: that ends by itself, or when the preset changes
std::optional<std::string> GetRayReconstructionUnavailableReason()
{
   const RayReconstruction state = GetRuntimeInfo().ray_reconstruction;
   if (!state.supported)
      return state.refusal.empty() ? "Needs DLSS in a 64-bit Vulkan game" : std::format("Not available: {}", state.refusal);
   return state.dynamic_resolution ? std::optional<std::string>("Not available with a dynamic resolution") : std::nullopt;
}
} // namespace

void Register()
{
   const std::array settings = {
      Settings::Setting{
         .key = Effects::SR::Keys::SR_PROVIDER.key,
         .label = "Super Resolution Provider",
         .tooltip = "Temporal anti-aliasing and super_resolution backend replacing the game's TAA.",
         .section = Settings::Section::SuperResolution,
         .default_value = int32_t(Provider::Auto),
         .enum_labels = PROVIDER_LABELS,
         .is_visible = []() { return options.enable && Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12, Api::Vulkan}); },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_DLSS_PRESET.key,
         .label = "DLSS Preset",
         .tooltip = "DLSS model preset hint (Default lets NVIDIA pick; E/F are legacy CNN, J/K/L/M are Transformer models).",
         .section = Settings::Section::SuperResolution,
         .default_value = 0,
         .enum_labels = DLSS_PRESET_LABELS,
         .is_visible = []() { return options.enable && IsWanted(Type::Dlss) && !RunsRayReconstruction(GetRuntimeInfo()); },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_RAY_RECONSTRUCTION.key,
         .label = "DLSS Ray Reconstruction",
         .tooltip = "Denoises ray tracing with DLSS, in place of the game's own denoisers.",
         .section = Settings::Section::SuperResolution,
         .default_value = false,
         .is_visible = []() { return options.enable && options.ray_reconstruction && IsWanted(Type::Dlss); },
         .disabled_reason = &GetRayReconstructionUnavailableReason,
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_RAY_RECONSTRUCTION_PRESET.key,
         .label = "Ray Reconstruction Preset",
         .tooltip = "Ray Reconstruction model preset hint (Default lets NVIDIA pick; D is a Transformer model, E the latest of them, F is RR 2, the default model, slightly slower than D and E).",
         .section = Settings::Section::SuperResolution,
         .default_value = 0,
         .enum_labels = RAY_RECONSTRUCTION_PRESET_LABELS,
         .is_visible =
            []() {
               return options.enable && options.ray_reconstruction && IsWanted(Type::Dlss) && Settings::Get(Effects::SR::Keys::SR_RAY_RECONSTRUCTION) &&
                  !GetRayReconstructionUnavailableReason();
            },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_FSR4_MODEL.key,
         .label = "FSR 4 Model",
         .tooltip = "Auto uses the best supported model. An unsupported selection falls back to Auto.",
         .section = Settings::Section::SuperResolution,
         .default_value = 0,
         .enum_labels = ::FidelityFX::FSR4_MODEL_LABELS,
         .is_visible = []() { return options.enable && IsWanted(Type::Fsr4); },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_LUMA_TAA_QUALITY.key,
         .label = "Luma TAA Quality",
         .tooltip = "Low: the fastest, for weaker GPUs.\nMedium: sharper in motion, for a little more than the cost of Low.\nHigh: sharper textures and steadier in motion, but over twice as heavy as Low and uses more video memory.",
         .section = Settings::Section::SuperResolution,
         .default_value = int32_t(LumaTaa::MEDIUM_QUALITY),
         .enum_labels = LUMA_TAA_QUALITY_LABELS,
         .is_visible = []() { return options.enable && IsWanted(Type::LumaTaa); },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_LUMA_TAA_REDUCE_HIGHLIGHT_FLICKER.key,
         .label = "Luma TAA Reduce Highlight Flicker",
         .tooltip = "Steadies bright highlights on thin details like wires, poles and edges, but makes them dimmer.\nOnly works at native resolution (100% render scale).",
         .section = Settings::Section::SuperResolution,
         .default_value = false,
         .is_visible = []() { return options.enable && IsWanted(Type::LumaTaa); },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_VELOCITY_FACTOR.key,
         .label = "FSR Motion Vector Scale",
         .tooltip = "FSR 3 temporal stability factor for bright pixels (0 = more stable, 1 = default).",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Test,
         .default_value = 1.f,
         .range = Settings::Range{0.f, 1.f},
         .format = "%.2f",
         .is_visible = []() { return options.enable && IsWanted(Type::Fsr3); },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_DEBUG_VIEW.key,
         .label = "FSR Debug View",
         .tooltip = "Makes FSR 3/4 draw its internal debug visualization in its output.",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Development,
         .default_value = false,
         .is_visible = []() {
            return options.enable && (IsWanted(Type::Fsr3) || IsWanted(Type::Fsr4));
         },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_AUTO_EXPOSURE.key,
         .label = "Auto Exposure Override",
         .tooltip = "Overrides the game's SR auto-exposure flag (Default uses the game's setting).",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Development,
         .default_value = 0,
         .enum_labels = AUTO_EXPOSURE_LABELS,
         .is_visible = []() { return options.enable && GetRuntimeInfo().active_provider != Type::None; },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_PRE_EXPOSURE.key,
         .label = "Pre-Exposure Override",
         .tooltip = "Overrides the pre-exposure passed to SR when > 0.",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Development,
         .default_value = 0.f,
         .range = Settings::Range{0.f, 10.f, false},
         .format = "%.4f",
         .is_visible = []() { return options.enable && GetRuntimeInfo().active_provider != Type::None; },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_LUMA_TAA_RESURRECTION.key,
         .label = "Luma TAA Resurrection",
         .tooltip = "Off, the history resurrection layer is still written but never read.",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Development,
         .default_value = true,
         .is_visible = []() { return options.enable && IsWanted(Type::LumaTaa); },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_LUMA_TAA_MOVING_EDGE.key,
         .label = "Luma TAA Moving Edge Rejection",
         .tooltip = "Off, moving edges are still recorded but no history is rejected for one.",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Development,
         .default_value = true,
         .is_visible = []() { return options.enable && IsWanted(Type::LumaTaa); },
      },
      Settings::Setting{
         .key = Effects::SR::Keys::SR_LUMA_TAA_REPEAT_CHECK.key,
         .label = "Luma TAA Repeated Sample Check",
         .tooltip = "Off, the samples are still written but never read.",
         .section = Settings::Section::SuperResolution,
         .visibility = Settings::Visibility::Development,
         .default_value = true,
         .is_visible = []() { return options.enable && IsWanted(Type::LumaTaa); },
      },
   };
   Settings::Register(settings, Settings::Kind::Luma);
   Settings::Compatibility::Register(RULES);
}

bool IsNeeded()
{
   return options.enable;
}

Provider GetProvider()
{
   const int32_t index = Settings::Get(Effects::SR::Keys::SR_PROVIDER);
   return (index >= 0 && index < int32_t(Provider::Count)) ? Provider(index) : Provider::None;
}

uint32_t GetDlssRenderPreset()
{
   const int32_t index = Settings::Get(Effects::SR::Keys::SR_DLSS_PRESET);
   return (index >= 0 && size_t(index) < DLSS_PRESET_VALUES.size()) ? DLSS_PRESET_VALUES[size_t(index)] : 0u;
}

float GetFsrVelocityFactor()
{
   return std::clamp(Settings::Get(Effects::SR::Keys::SR_VELOCITY_FACTOR), 0.f, 1.f);
}

bool IsDebugViewEnabled()
{
#if DEVELOPMENT
   return Settings::Get(Effects::SR::Keys::SR_DEBUG_VIEW);
#else
   return false;
#endif
}

float GetCustomPreExposure()
{
#if DEVELOPMENT
   return Settings::Get(Effects::SR::Keys::SR_PRE_EXPOSURE);
#else
   return 0.f;
#endif
}

Hooks::D3D12::Functions GetD3D12Functions()
{
   Hooks::D3D12::Functions functions;
   if (!IsNeeded())
      return functions;
   using enum Hooks::D3D12::Function;
   for (const Hooks::D3D12::Function fn : {CreateResource, CreateDescriptorHeap, CreateView, CopyDescriptors, SetDescriptorHeaps, SetRootSignature,
           SetRootArguments, SetPipelineState, OMSetRenderTargets, SetFixedState, ResourceBarrier, Reset, ClearState})
      functions.set(size_t(fn));
   return functions;
}

void PublishRuntimeInfo(const RuntimeInfo& info)
{
   std::scoped_lock lock(runtime_info_mutex);
   runtime_info = info;
}

RuntimeInfo GetRuntimeInfo()
{
   std::scoped_lock lock(runtime_info_mutex);
   return runtime_info;
}

std::string GetPreparationStatus(const RuntimeInfo& info)
{
   const Type wanted = GetWantedType(info.provider, info.backends);
   if (wanted == Type::None || !info.backends[size_t(wanted)].preparing)
      return {};
   return std::format("{} is being prepared, {} until then", GetTypeName(wanted), info.active_provider == Type::LumaTaa ? "Luma TAA runs" : "the game's own image is shown");
}

bool IsActive()
{
   return options.enable && GetProvider() != Provider::None && GetRuntimeInfo().active_provider != Type::None;
}

bool IsRayReconstructionActive()
{
   if (!options.ray_reconstruction || !Settings::IsEnabled())
      return false;
   std::scoped_lock lock(runtime_info_mutex);
   return runtime_info.ray_reconstruction.active;
}

bool RunsRayReconstruction(const RuntimeInfo& info)
{
   return info.ray_reconstruction.active && info.settings.ray_reconstruction;
}

std::string GetRayReconstructionObstacle(const RuntimeInfo& info)
{
   if (!options.ray_reconstruction)
      return "The game doesn't give what it needs";
   if (const std::optional<std::string> reason = GetRayReconstructionUnavailableReason())
      return *reason;
   if (!Settings::Get(Effects::SR::Keys::SR_RAY_RECONSTRUCTION))
      return "It's switched off";
   if (info.active_provider != Type::Dlss)
      return "DLSS doesn't run";
   return info.ray_reconstruction.refusal.empty() ? info.ray_reconstruction.missing : info.ray_reconstruction.refusal;
}

void PublishRecord(const Record& record)
{
   PublishRuntimeInfo({.enabled = IsNeeded(),
      .provider = GetProvider(),
      .active_provider = record.active_provider,
      .drew_this_frame = record.drew_this_frame,
      .backends = record.capabilities,
      .settings = record.last_settings,
      .last_draw = record.last_draw,
      .jitter_phases = record.last_jitter_phases,
      .ray_reconstruction = record.ray_reconstruction});
}

void ChooseActiveProvider(Record& record)
{
   if (!record.provider)
      record.provider = GetProvider();
   record.active_provider = ResolveActiveProvider(*record.provider, record.capabilities);
   PublishRecord(record);
}

void UpdateActiveProvider(Record& record)
{
   if (ResolveActiveProvider(*record.provider, record.capabilities) == record.active_provider)
      return;
   ChooseActiveProvider(record);
   record.force_reset = true;
}

void UpdateAtPresent(Record& record, Device device)
{
   record.provider = GetProvider();
   const Type next_type = ResolveActiveProvider(*record.provider, record.capabilities);
   if (next_type != record.active_provider)
   {
      record.active_provider = next_type;
      record.force_reset = true;
   }
   const uint32_t sr_type_value = uint32_t(record.active_provider == Type::None ? -1 : int32_t(record.active_provider));
   if (Resources::LumaCBuffers::cb_luma_global_settings.SRType != sr_type_value)
   {
      Resources::LumaCBuffers::cb_luma_global_settings.SRType = sr_type_value;
      Resources::LumaCBuffers::MarkSettingsDirty();
   }
   const DeviceData* data = Devices::Find(device);
   const Resolutions resolutions = data ? data->GetResolutions() : Devices::DefaultResolutions();
   Resources::Samplers::SetLodBiasOffset(device, GetMipLODBias(float(resolutions.render.y), float(resolutions.output.y)));
   RayReconstruction& ray_reconstruction = record.ray_reconstruction;
   ray_reconstruction.dynamic_resolution = resolutions.render_range.has_value();
   ray_reconstruction.active = options.ray_reconstruction && Settings::Get(Effects::SR::Keys::SR_RAY_RECONSTRUCTION) && record.active_provider == Type::Dlss &&
      ray_reconstruction.supported && ray_reconstruction.refusal.empty() && !ray_reconstruction.dynamic_resolution;
   if (!ray_reconstruction.active)
      ray_reconstruction.missing.clear();
   // Before the draw is forgotten: the dev tools see the frame that just ended
   PublishRecord(record);
   record.drew_this_frame = false;
}

bool CanReleaseUnselected(const Record& record)
{
   // Not while Luma is off, nor while the user's choice can't run now: either can end at any time
   return Settings::IsEnabled() && (record.active_provider != Type::None || GetProvider() == Provider::None);
}

std::optional<Prepared> PrepareDraw(const Record& record, Type type, Device device, const DrawOverrides& overrides)
{
   if (type == Type::None || type == Type::Count)
      return std::nullopt;
   const DeviceData* data = Devices::Find(device);
   const FrameInfo frame = data ? data->GetFrameInfo() : FrameInfo{.resolutions = Devices::DefaultResolutions()};
   Prepared prepared = {BuildSettingsData(GetOptions(), frame.resolutions, overrides), BuildDrawParams(frame.resolutions, frame.camera, frame.timing, overrides)};
   if (type == Type::Fsr4)
      prepared.settings.fsr4_model = ::FidelityFX::GetFsr4Model(uint32_t(Settings::Get(Effects::SR::Keys::SR_FSR4_MODEL)));
   else if (type == Type::LumaTaa)
      prepared.settings.luma_taa_quality = uint32_t(std::clamp(Settings::Get(Effects::SR::Keys::SR_LUMA_TAA_QUALITY), 0, int32_t(LumaTaa::QUALITY_COUNT) - 1));
   prepared.params.reset |= record.force_reset;
   const uint32_t min_res = record.capabilities[size_t(type)].min_resolution;
   if (prepared.settings.output_width < min_res || prepared.settings.output_height < min_res || prepared.params.render_width < min_res ||
      prepared.params.render_height < min_res)
      return std::nullopt;
   return prepared;
}

void FinishDraw(Record& record, Device device, const Prepared& prepared, bool succeeded)
{
   if (!succeeded)
   {
      record.force_reset = true;
      return;
   }
   record.force_reset = false;
   record.drew_this_frame = true;
   record.last_settings = prepared.settings;
   record.last_draw = prepared.params;
   if (DeviceData* data = Devices::Find(device))
      data->MarkPass(PassMarker::Sr);
   PublishRecord(record);
}

#if DEVELOPMENT
Trace::Capture::SrInfo DescribeDraw(const Record& record, const Prepared& prepared, bool succeeded, bool copy_back)
{
   const SettingsData& settings = prepared.settings;
   const DrawParams& params = prepared.params;
   return {
      .backend = std::string(GetTypeName(record.active_provider)),
      .provider_version = record.capabilities[size_t(record.active_provider)].provider_version,
      .render_width = params.render_width,
      .render_height = params.render_height,
      .output_width = settings.output_width,
      .output_height = settings.output_height,
      .dynamic_resolution = settings.dynamic_resolution,
      .hdr = settings.hdr,
      .inverted_depth = settings.inverted_depth,
      .auto_exposure = settings.auto_exposure,
      .mvs_jittered = settings.mvs_jittered,
      .reset = params.reset,
      .succeeded = succeeded,
      .copy_back = copy_back,
      .jitter_x = params.jitter_x,
      .jitter_y = params.jitter_y,
      .jitter_phases = record.last_jitter_phases,
      .vert_fov = params.vert_fov,
      .near_plane = params.near_plane,
      .far_plane = params.far_plane,
      .pre_exposure = params.pre_exposure,
      .mvs_x_scale = params.mvs_scale.x,
      .mvs_y_scale = params.mvs_scale.y,
      .sharpness = params.user_sharpness,
      .velocity_factor = params.fsr_velocity_factor,
      .ray_reconstruction = settings.ray_reconstruction,
      .ray_reconstruction_preset = settings.ray_reconstruction_preset,
   };
}
#endif
} // namespace SR
} // namespace Effects
} // namespace Luma
