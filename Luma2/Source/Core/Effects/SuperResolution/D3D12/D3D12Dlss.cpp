#include "Effects/SuperResolution/D3D12/D3D12Dlss.hpp"

#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <vector>

#include "Compatibility/CompatibilityModule.hpp"
#include "Effects/SuperResolution/DlssCommon.hpp"
#include "Effects/SuperResolution/NgxUsers.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>
#endif

namespace Luma {
namespace Effects {
namespace SR {
namespace D3D12 {
namespace Dlss {
bool Init([[maybe_unused]] State& state, [[maybe_unused]] ID3D12Device* device)
{
   Deinit(state);
   state.capabilities.initialized = true;
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   if (!device)
      return false;
   Hooks::Scope::Guard scope;
   const std::filesystem::path data_path = System::Modules::GetPath(System::Modules::GetSelf()).parent_path();
   const std::wstring data_dir = data_path.empty() ? L"." : data_path.wstring();
   const auto dlss = System::Paths::GetRuntimeDirectory(L"DLSS", L"nvngx_dlss.dll");
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   // When SR starts first, NGX must still be able to find the DLSS-G runtime on a later provider switch.
   const auto fg_path = System::Paths::GetRuntimeDirectory(L"Streamline", L"sl.interposer.dll", L"Streamline");
   const wchar_t* feature_paths[] = {dlss.c_str(), fg_path.c_str(), data_dir.c_str()};
#else
   const wchar_t* feature_paths[] = {dlss.c_str(), data_dir.c_str()};
#endif
   const NVSDK_NGX_FeatureCommonInfo info = {.PathListInfo = {feature_paths, uint32_t(std::size(feature_paths))}};
   NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
   {
      std::scoped_lock lock(NgxUsers::d3d12.mutex);
      result = NVSDK_NGX_D3D12_Init_with_ProjectID(
         DlssCommon::PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, DlssCommon::ENGINE_VERSION, data_dir.c_str(), device, &info);
      if (NVSDK_NGX_SUCCEED(result))
         NgxUsers::d3d12.count++;
   }
   if (NVSDK_NGX_FAILED(result))
   {
      Log::Info("SR: D3D12 DLSS not available (0x{:08X})", uint32_t(result));
      return false;
   }
   Hooks::Scope::AddIgnoredModule(GetModuleHandleW(L"nvngx_dlss.dll"));
   Hooks::Scope::AddIgnoredModule(GetModuleHandleW(L"_nvngx.dll"));
   state.device = device;
   state.capabilities.min_resolution = 32;
   result = NVSDK_NGX_D3D12_GetCapabilityParameters(&state.capabilities_params);
   if (NVSDK_NGX_SUCCEED(result) && state.capabilities_params)
   {
      int available = 0;
      state.capabilities_params->Get(NVSDK_NGX_EParameter_SuperSampling_Available, &available);
      state.capabilities.supported = available > 0;
      state.capabilities.auto_selectable = state.capabilities.supported;
   }
   else
      Log::Info("SR: D3D12 DLSS capability query failed (0x{:08X})", uint32_t(result));
   if (state.capabilities.supported)
   {
      state.capabilities.provider_version = "NGX D3D12";
      Log::Info("SR: D3D12 DLSS initialized");
   }
   else if (state.capabilities_params)
   {
      int feature_result = 0;
      if (NVSDK_NGX_SUCCEED(state.capabilities_params->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &feature_result)))
         Log::Info("SR: D3D12 DLSS capability unavailable (feature result 0x{:08X})", uint32_t(feature_result));
   }
   return state.capabilities.supported;
#else
   return false;
#endif
}

void ReleaseResources([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   state.feature = nullptr;
   state.runtime_params = nullptr;
   Hooks::Lifetime::D3D12::Replace(state.feature_lifetime, nullptr);
#endif
}

uint32_t ReleaseRetired([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   std::vector<Retired::Feature> features;
   uint32_t held = 0;
   {
      std::scoped_lock lock(state.retired->mutex);
      features.swap(state.retired->features);
      held = state.retired->held;
   }
   Hooks::Scope::Guard scope;
   for (const Retired::Feature& feature : features)
   {
      NVSDK_NGX_D3D12_ReleaseFeature(feature.handle);
      NVSDK_NGX_D3D12_DestroyParameters(feature.params);
   }
   return held;
#else
   return 0;
#endif
}

void Deinit([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   ReleaseResources(state);
   const uint32_t held = ReleaseRetired(state);
   Hooks::Scope::Guard scope;
   if (state.capabilities_params)
   {
      NVSDK_NGX_D3D12_DestroyParameters(state.capabilities_params);
      state.capabilities_params = nullptr;
   }
   if (state.device)
   {
      std::scoped_lock lock(NgxUsers::d3d12.mutex);
      // NGX can't end under a feature that a list may still run: it stays, with this user of it
      if (held > 0)
         Log::Warning("SR: NGX stays loaded, command lists still hold {} of its features", held);
      else if (--NgxUsers::d3d12.count == 0 && !Compatibility::HasGameD3D12Ngx())
         NVSDK_NGX_D3D12_Shutdown1(state.device.Get());
      state.device.Reset();
   }
#endif
   state.capabilities = {};
   state.settings = {};
}

bool UpdateSettings([[maybe_unused]] State& state, [[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] const SettingsData& settings)
{
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   if (!command_list || !state.capabilities.supported || !state.capabilities_params)
      return false;
   if (state.feature && state.runtime_params && state.settings == settings)
      return true;

   Hooks::Scope::Guard scope;
   ReleaseResources(state);
   ReleaseRetired(state); // Their memory is for the next one

   NVSDK_NGX_Parameter* runtime_params = nullptr;
   NVSDK_NGX_Result result = NVSDK_NGX_D3D12_AllocateParameters(&runtime_params);
   if (NVSDK_NGX_FAILED(result) || !runtime_params)
   {
      state.refusal = {std::format("NGX made no parameters (0x{:08X})", uint32_t(result)), true};
      return false;
   }

   const int quality_mode = DlssCommon::SelectPerfQualityMode(state.capabilities_params, settings);
   DlssCommon::ApplyRuntimeParams(runtime_params, settings);
   NVSDK_NGX_Parameter_SetI(runtime_params, NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, state.frees_memory);

   NVSDK_NGX_DLSS_Create_Params create_params = {};
   create_params.Feature.InTargetWidth = settings.output_width;
   create_params.Feature.InTargetHeight = settings.output_height;
   const Math::uint2 create_size = DlssCommon::GetCreateSize(settings);
   create_params.Feature.InWidth = create_size.x;
   create_params.Feature.InHeight = create_size.y;
   create_params.Feature.InPerfQualityValue = static_cast<NVSDK_NGX_PerfQuality_Value>(quality_mode);
   create_params.InFeatureCreateFlags = DlssCommon::BuildCreateFlags(settings);

   NVSDK_NGX_Handle* feature = nullptr;
   result = NGX_D3D12_CREATE_DLSS_EXT(command_list, 1, 1, &feature, runtime_params, &create_params);
   if (NVSDK_NGX_FAILED(result))
   {
      NVSDK_NGX_Parameter_SetUI(runtime_params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_DLSS_Hint_Render_Preset_Default);
      create_params.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_Balanced;
      result = NGX_D3D12_CREATE_DLSS_EXT(command_list, 1, 1, &feature, runtime_params, &create_params);
   }
   if (NVSDK_NGX_FAILED(result) || !feature)
   {
      NVSDK_NGX_D3D12_DestroyParameters(runtime_params);
      state.refusal = {std::format("NGX made no feature (0x{:08X}), {}", uint32_t(result), FormatSizes(settings)), DlssCommon::CanHeal(result)};
      return false;
   }

   struct HeldFeature
   {
      std::shared_ptr<Retired> retired;
      Retired::Feature feature;
   };

   {
      std::scoped_lock lock(state.retired->mutex);
      state.retired->held++;
   }
   Microsoft::WRL::ComPtr<IUnknown> holder;
   holder.Attach(Hooks::Lifetime::CreateStateHolder(new HeldFeature{state.retired, {feature, runtime_params}}, nullptr, [](void* attached, const void*) {
      const std::unique_ptr<HeldFeature> held(static_cast<HeldFeature*>(attached));
      std::scoped_lock lock(held->retired->mutex);
      held->retired->features.push_back(held->feature);
      held->retired->held--;
   }));
   Hooks::Lifetime::D3D12::Replace(state.feature_lifetime, std::move(holder));
   state.feature = feature;
   state.runtime_params = runtime_params;
   state.settings = settings;
   return true;
#else
   return false;
#endif
}

bool Evaluate([[maybe_unused]] State& state, [[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] const DrawInputs<ID3D12Resource>& inputs,
   [[maybe_unused]] const DrawParams& params)
{
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   if (!state.capabilities.supported || !state.feature || !state.runtime_params || !command_list)
      return false;
   Hooks::Lifetime::D3D12::Reference(command_list, state.feature_lifetime);
   Hooks::Scope::Guard scope;
   NVSDK_NGX_D3D12_DLSS_Eval_Params eval = {};
   eval.pInDepth = inputs.depth_buffer;
   eval.pInMotionVectors = inputs.motion_vectors;
   eval.InRenderSubrectDimensions.Width = params.render_width ? params.render_width : state.settings.render_width;
   eval.InRenderSubrectDimensions.Height = params.render_height ? params.render_height : state.settings.render_height;
   eval.Feature.pInColor = inputs.source_color;
   eval.Feature.pInOutput = inputs.output_color;
   eval.pInExposureTexture = inputs.exposure;
   if (params.pre_exposure != 0.f)
      eval.InPreExposure = params.pre_exposure;
   eval.InReset = params.reset ? 1 : 0;
   eval.InMVScaleX = params.mvs_scale.x;
   eval.InMVScaleY = params.mvs_scale.y;
   eval.InJitterOffsetX = params.jitter_x;
   eval.InJitterOffsetY = params.jitter_y;
   const NVSDK_NGX_Result result = NGX_D3D12_EVALUATE_DLSS_EXT(command_list, state.feature, state.runtime_params, &eval);
   if (NVSDK_NGX_FAILED(result))
   {
      state.refusal = {std::format("its evaluation failed (0x{:08X})", uint32_t(result)), DlssCommon::CanHeal(result)};
   }
   return NVSDK_NGX_SUCCEED(result);
#else
   return false;
#endif
}

int GetJitterPhases(const State& state)
{
   return DlssCommon::ComputeJitterPhases(state.settings);
}
} // namespace Dlss
} // namespace D3D12
} // namespace SR
} // namespace Effects
} // namespace Luma
