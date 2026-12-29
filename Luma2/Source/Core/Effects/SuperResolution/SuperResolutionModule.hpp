#pragma once

#include <array>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "Common/Device.hpp"
#include "Common/Math.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Hooks/HookFunctions.hpp"
#include "Resources/Resources.hpp"
#include "FidelityFX/Fsr4Models.hpp"
#include "Effects/SuperResolution/SuperResolution.hpp"

#if DEVELOPMENT
namespace Luma {
namespace Trace {
namespace Capture {
struct SrInfo;
} // namespace Capture
} // namespace Trace
} // namespace Luma
#endif

namespace Luma {
namespace Effects {
namespace SR {
enum class Provider : uint8_t
{
   None = 0,
   Auto,
   Dlss,
   Fsr3,
   Fsr4,
   XeSS,
   LumaTaa,
   Count,
};

constexpr size_t TYPE_COUNT = size_t(Type::Count);

constexpr std::string_view GetTypeName(Type type)
{
   switch (type)
   {
   case Type::Dlss: return "DLSS";
   case Type::Fsr3: return "FSR 3";
   case Type::Fsr4: return "FSR 4";
   case Type::XeSS: return "XeSS";
   case Type::LumaTaa: return "Luma TAA";
   default: return "None";
   }
}

// Where the provider's messages are: in a 32 bit game all but Luma TAA run in the helper
constexpr std::string_view GetLogName([[maybe_unused]] Type type)
{
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   if (type != Type::LumaTaa)
      return "Luma-Upscaler.log";
#endif
   return "Luma.log";
}

constexpr bool MatchesProvider(Provider provider, Type type)
{
   switch (provider)
   {
   case Provider::None: return type == Type::None;
   case Provider::Auto: return false;
   case Provider::Dlss: return type == Type::Dlss;
   case Provider::Fsr3: return type == Type::Fsr3;
   case Provider::Fsr4: return type == Type::Fsr4;
   case Provider::XeSS: return type == Type::XeSS;
   case Provider::LumaTaa: return type == Type::LumaTaa;
   default: return false;
   }
}

struct SettingsData
{
   uint32_t output_width = 1;
   uint32_t output_height = 1;
   uint32_t render_width = 1;
   uint32_t render_height = 1;
   bool dynamic_resolution = false;
   bool hdr = true;
   bool inverted_depth = false;
   bool mvs_jittered = false;
   bool auto_exposure = false;
   uint32_t render_preset = 0;
   bool firefly_swatter = false;
   ::FidelityFX::Fsr4Model fsr4_model = ::FidelityFX::Fsr4Model::Auto;
   uint32_t max_render_width = 1;
   uint32_t max_render_height = 1;
   uint32_t luma_taa_quality = 1; // 0 Low, 1 Medium, 2 High
   bool ray_reconstruction = false; // Of DLSS. Its preset is NGX's value.
   uint32_t ray_reconstruction_preset = 0;

   bool operator==(const SettingsData&) const = default;
};

struct Capabilities
{
   bool initialized = false;
   bool supported = false;
   bool auto_selectable = true;
   uint32_t min_resolution = 32;
   std::string provider_version;
   uint32_t fsr4_supported_models = 0;
   bool requires_dx12_interop = false;
   std::string refusal; // Why it can't run what the game draws, empty when it can. Another one runs until it's asked again.
   uint32_t retry_seconds = 0; // Until then it isn't asked again
   bool can_try = true; // While another one runs. Otherwise it only comes back when the user picks it.
   bool prepared = true; // The 64 bit helper can draw with it at once. Another one draws until then.
   bool preparing = false; // It's making its pipelines now
};

// DLSS Ray Reconstruction, a mode of DLSS
struct RayReconstruction
{
   bool supported = false;
   std::string refusal; // Why it isn't supported, or can't run what the game draws
   uint32_t retry_seconds = 0;
   bool dynamic_resolution = false; // The game's, which it can't have
   bool active = false; // Since the last present (IsRayReconstructionActive)
   std::string missing; // Why the last draw was plain DLSS's all the same
};

struct DrawParams
{
   uint32_t render_width = 0;
   uint32_t render_height = 0;
   float jitter_x = 0.f;
   float jitter_y = 0.f;
   Math::float2 mvs_scale = {1.f, 1.f};
   float vert_fov = 0.f;
   float near_plane = 0.01f;
   float far_plane = 1000.f;
   float pre_exposure = 0.f;
   float time_delta = 1.f / 60.f;
   uint64_t frame_index = 0;
   bool reset = false;
   float user_sharpness = -1.f;
   float fsr_velocity_factor = 1.f;
   bool debug_view = false;
   // The camera's
   bool has_matrices = false;
   std::array<float, 16> world_to_view = {};
   std::array<float, 16> view_to_clip = {};
};

template <typename ResourceT>
struct DrawInputs
{
   ResourceT* output_color = nullptr;
   ResourceT* source_color = nullptr;
   ResourceT* motion_vectors = nullptr;
   ResourceT* depth_buffer = nullptr;
   ResourceT* exposure = nullptr;
   ResourceT* bias_mask = nullptr;
   ResourceT* transparency_alpha = nullptr;
   // Ray Reconstruction's guides
   ResourceT* diffuse_albedo = nullptr;
   ResourceT* specular_albedo = nullptr;
   ResourceT* normals_roughness = nullptr;
   ResourceT* specular_hit_distance = nullptr;
   ResourceT* color_before_transparency = nullptr;
   ResourceT* depth_of_field = nullptr;
};

// Compile-time contract satisfied by every per-API SR backend State struct (no virtual inheritance)
template <typename StateT, typename ContextT, typename ResourceT>
concept SrBackend = requires(StateT& state, const StateT& constant, ContextT* ctx, const SettingsData& settings, const DrawInputs<ResourceT>& inputs, const DrawParams& params) {
   { state.capabilities } -> std::convertible_to<const Capabilities&>;
   { UpdateSettings(state, ctx, settings) } -> std::same_as<bool>;
   { Evaluate(state, ctx, inputs, params) } -> std::same_as<bool>;
   { GetJitterPhases(constant) } -> std::same_as<int>;
   { Deinit(state) } -> std::same_as<void>;
   { ReleaseResources(state) } -> std::same_as<void>;
};

struct RuntimeInfo
{
   bool enabled = false;
   Provider provider = Provider::None;
   Type active_provider = Type::None;
   bool drew_this_frame = false;
   bool suppressed = false;
   std::array<Capabilities, TYPE_COUNT> backends = {};
   SettingsData settings = {};
   DrawParams last_draw = {};
   int jitter_phases = 8;
   RayReconstruction ray_reconstruction;
};

// ---- Pure helpers ----

constexpr int GetDefaultJitterPhases()
{
   return 8;
}

constexpr float HaltonSequence(uint32_t index, uint32_t base)
{
   index += 1;
   float result = 0.f;
   const float inv_base = 1.f / float(base);
   float fraction = inv_base;
   while (index > 0)
   {
      result += float(index % base) * fraction;
      index /= base;
      fraction *= inv_base;
   }
   return result - 0.5f;
}

// A device's choice of provider and what its draws did, the same on both APIs. Each API keeps its providers' states and native
// resources itself.
struct Record
{
   std::array<Capabilities, TYPE_COUNT> capabilities = {};
   std::optional<Provider> provider; // The user's choice, which only a present changes
   Type active_provider = Type::None;
   bool drew_this_frame = false;
   // A provider change or a failed draw: the next draw that succeeds starts the provider's history again
   bool force_reset = false;
   SettingsData last_settings;
   DrawParams last_draw;
   int last_jitter_phases = GetDefaultJitterPhases();
   RayReconstruction ray_reconstruction;
};

struct Prepared
{
   SettingsData settings;
   DrawParams params;
};

enum class InputUsage : uint8_t
{
   Required,
   Optional,
   Output,
};

template <typename Resource>
struct InputBinding
{
   uint64_t key;
   Resource* DrawInputs<Resource>::* field;
   InputUsage usage;
};

template <typename Resource>
inline constexpr auto INPUT_BINDINGS = [] {
   using Inputs = DrawInputs<Resource>;
   using Binding = InputBinding<Resource>;
   namespace DB = Resources::Database;
   return std::array{
      Binding{DB::Sr::COLOR, &Inputs::source_color, InputUsage::Required},
      Binding{DB::Scene::DEPTH, &Inputs::depth_buffer, InputUsage::Required},
      Binding{DB::Scene::MOTION_VECTORS, &Inputs::motion_vectors, InputUsage::Required},
      Binding{DB::Sr::OUTPUT, &Inputs::output_color, InputUsage::Output},
      Binding{DB::Sr::EXPOSURE, &Inputs::exposure, InputUsage::Optional},
      Binding{DB::Sr::REACTIVE, &Inputs::bias_mask, InputUsage::Optional},
      Binding{DB::Sr::TRANSPARENCY, &Inputs::transparency_alpha, InputUsage::Optional},
   };
}();

// Apart from the others: only a draw of Ray Reconstruction reads them. Without a required one the draw is plain DLSS's.
template <typename Resource>
inline constexpr auto GUIDE_BINDINGS = [] {
   using Inputs = DrawInputs<Resource>;
   using Binding = InputBinding<Resource>;
   namespace Sr = Resources::Database::Sr;
   return std::array{
      Binding{Sr::DIFFUSE_ALBEDO, &Inputs::diffuse_albedo, InputUsage::Required},
      Binding{Sr::SPECULAR_ALBEDO, &Inputs::specular_albedo, InputUsage::Required},
      Binding{Sr::NORMALS_ROUGHNESS, &Inputs::normals_roughness, InputUsage::Required},
      Binding{Sr::SPECULAR_HIT_DISTANCE, &Inputs::specular_hit_distance, InputUsage::Required},
      Binding{Sr::COLOR_BEFORE_TRANSPARENCY, &Inputs::color_before_transparency, InputUsage::Optional},
      Binding{Sr::DEPTH_OF_FIELD, &Inputs::depth_of_field, InputUsage::Optional},
   };
}();

template <typename Resource>
bool HasRequiredInputs(const DrawInputs<Resource>& inputs)
{
   for (const auto& binding : INPUT_BINDINGS<Resource>)
      if (binding.usage != InputUsage::Optional && !(inputs.*binding.field))
         return false;
   return true;
}

// DLSS has no use for the masks. The game may tag them only for the others, such as the Luma TAA that stands in while the helper prepares DLSS.
constexpr bool IsRead(Type type, uint64_t key)
{
   return type != Type::Dlss || (key != Resources::Database::Sr::REACTIVE && key != Resources::Database::Sr::TRANSPARENCY);
}

void PublishRecord(const Record& record);
// Once the providers are initialized
void ChooseActiveProvider(Record& record);
// After the capabilities changed before a draw
void UpdateActiveProvider(Record& record);
// At the device's present: the user's choice applied, SRType and the sampler LOD bias set, the record published, the frame's draw
// forgotten
void UpdateAtPresent(Record& record, Device device);
// Whether that present counts for Providers::ReleaseUnselected
bool CanReleaseUnselected(const Record& record);
// For the active provider, or one that may become it. Empty without one, or below its minimum size.
std::optional<Prepared> PrepareDraw(const Record& record, Type type, Device device, const DrawOverrides& overrides);
void FinishDraw(Record& record, Device device, const Prepared& prepared, bool succeeded);
#if DEVELOPMENT
Trace::Capture::SrInfo DescribeDraw(const Record& record, const Prepared& prepared, bool succeeded, bool copy_back);
#endif

float GetMipLODBias(float render_height, float output_height);

// The supported ones in the order they're wanted: the user's choice, then Auto's. Type::None after the last.
std::array<Type, TYPE_COUNT> GetProviderOrder(Provider provider, const std::array<Capabilities, TYPE_COUNT>& backends);
Type GetAutoProvider(const std::array<Capabilities, TYPE_COUNT>& backends);
// The first of the order that isn't refused. The saved choice stays what the user picked.
Type GetWantedType(Provider provider, const std::array<Capabilities, TYPE_COUNT>& backends);
// That one once the 64 bit helper can draw with it, Luma TAA until then
Type ResolveActiveProvider(Provider provider, const std::array<Capabilities, TYPE_COUNT>& backends);
SettingsData BuildSettingsData(const Options& options, const Resolutions& resolutions, const DrawOverrides& overrides);
// Of a Ray Reconstruction draw, from those of the DLSS draw it replaces: without what only DLSS has
SettingsData BuildRayReconstructionSettings(SettingsData settings);
DrawParams BuildDrawParams(const Resolutions& resolutions, const Camera& camera, const Timing& timing, const DrawOverrides& overrides);

void SetOptions(const Options& options);
const Options& GetOptions();
void Register();
bool IsNeeded();
Provider GetProvider();
uint32_t GetDlssRenderPreset();
float GetFsrVelocityFactor();
bool IsDebugViewEnabled();
float GetCustomPreExposure();

Hooks::D3D12::Functions GetD3D12Functions();

// Runtime status snapshot (any thread) for UI, luma_status, and luma_sr_state
void PublishRuntimeInfo(const RuntimeInfo& info);
RuntimeInfo GetRuntimeInfo();
// Whether the last draw was Ray Reconstruction's, as the next one will be if nothing changes
bool RunsRayReconstruction(const RuntimeInfo& info);
// Why it doesn't run. Empty when it does, or isn't known yet.
std::string GetRayReconstructionObstacle(const RuntimeInfo& info);
// Why the user's choice, or Auto's first one, doesn't run. Empty when it does, or isn't known yet.
std::string GetRefusal(const RuntimeInfo& info);
// That the user's provider is being prepared, and what runs until then. Empty when it isn't.
std::string GetPreparationStatus(const RuntimeInfo& info);
// When that one is asked again, empty when it isn't
std::string GetRetry(const RuntimeInfo& info);

// What the user picked for the providers: after a change, what they refused is asked again
struct Selection
{
   Provider provider = Provider::None;
   uint32_t dlss_preset = 0;
   int32_t fsr4_model = 0;
   int32_t luma_taa_quality = 0;
   int32_t auto_exposure = 0;
   bool ray_reconstruction = false;
   int32_t ray_reconstruction_preset = 0;

   bool operator==(const Selection&) const = default;
};

Selection GetSelection();
std::array<bool, size_t(Provider::Count)> GetD3D11InteropRequirements();
} // namespace SR
} // namespace Effects
} // namespace Luma
