#include "Effects/SuperResolution/Vulkan/VulkanDlss.hpp"

#include <filesystem>
#include <format>
#include <iterator>
#include <utility>

#include "Effects/SuperResolution/DlssCommon.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"

#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
#include <nvsdk_ngx_helpers.h>

#include "Effects/SuperResolution/Vulkan/VulkanNgxApi.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxSession.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSdk.hpp"
#include "System/Modules.hpp"
#endif

namespace Luma {
namespace Effects {
namespace SR {
namespace Vulkan {
namespace Dlss {
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
struct Feature
{
   Feature() = default;
   Feature(const Feature&) = delete;
   Feature& operator=(const Feature&) = delete;

   ~Feature()
   {
      Hooks::Scope::Guard scope;
      const auto lock = NgxSession::LockCalls();
      if (handle)
         NVSDK_NGX_VULKAN_ReleaseFeature(handle);
      if (params)
         NVSDK_NGX_VULKAN_DestroyParameters(params);
   }

   NVSDK_NGX_Handle* handle = nullptr;
   NVSDK_NGX_Parameter* params = nullptr;
};

namespace {
// Each that succeeds needs a Stop, while the device lives
NVSDK_NGX_Result Start(const Hooks::Vulkan::DeviceDispatch& dispatch)
{
   const auto lock = NgxSession::LockCalls();
   const std::filesystem::path data_path = System::Modules::GetPath(System::Modules::GetSelf()).parent_path();
   const std::wstring data_dir = data_path.empty() ? L"." : data_path.wstring();
   const auto dlss = System::Paths::GetRuntimeDirectory(L"DLSS", L"nvngx_dlss.dll");
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   // NGX keeps the paths of its first start, which can be this one: Streamline's DLSS-G must be in them
   const auto fg_path = System::Paths::GetRuntimeDirectory(L"Streamline", L"sl.interposer.dll", L"Streamline");
   const wchar_t* feature_paths[] = {dlss.c_str(), fg_path.c_str(), data_dir.c_str()};
#else
   const wchar_t* feature_paths[] = {dlss.c_str(), data_dir.c_str()};
#endif
   const NVSDK_NGX_FeatureCommonInfo info = {.PathListInfo = {feature_paths, uint32_t(std::size(feature_paths))}};
   if (!NgxSession::AddUser(dispatch.device))
   {
      Log::Info("SR: no DLSS, NGX still has a destroyed Vulkan device's objects. Restart the game.");
      return NVSDK_NGX_Result_Fail;
   }
   const NVSDK_NGX_Result result = NVSDK_NGX_VULKAN_Init_with_ProjectID(DlssCommon::PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, DlssCommon::ENGINE_VERSION, data_dir.c_str(),
      dispatch.instance, dispatch.physical_device, dispatch.device, dispatch.get_instance_proc_addr, dispatch.get_device_proc_addr, &info, NVSDK_NGX_Version_API);
   if (NVSDK_NGX_FAILED(result))
   {
      NgxSession::RemoveUser(dispatch.device);
      return result;
   }
   NgxSession::SetStarted(dispatch.device);
   Hooks::Scope::AddIgnoredModule(GetModuleHandleW(L"nvngx_dlss.dll"));
   Hooks::Scope::AddIgnoredModule(GetModuleHandleW(L"_nvngx.dll"));
   return result;
}

// The last user's shuts NGX down (see NgxSession)
void Stop(VkDevice device)
{
   const auto lock = NgxSession::LockCalls();
   if (NgxSession::RemoveUser(device))
      NVSDK_NGX_VULKAN_Shutdown1(device);
}

NVSDK_NGX_Result CreateFeature(const State& state, VkCommandBuffer command_buffer, const SettingsData& settings, int quality_mode, Feature& feature)
{
   NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_CreationNodeMask, 1);
   NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_VisibilityNodeMask, 1);
   NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_Width, settings.render_width);
   NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_Height, settings.render_height);
   NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_OutWidth, settings.output_width);
   NVSDK_NGX_Parameter_SetUI(feature.params, NVSDK_NGX_Parameter_OutHeight, settings.output_height);
   NVSDK_NGX_Parameter_SetI(feature.params, NVSDK_NGX_Parameter_PerfQualityValue, quality_mode);
   NVSDK_NGX_Parameter_SetI(feature.params, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, DlssCommon::BuildCreateFlags(settings));
   NVSDK_NGX_Parameter_SetI(feature.params, NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
   return NVSDK_NGX_VULKAN_CreateFeature1(state.device, command_buffer, NVSDK_NGX_Feature_SuperSampling, feature.params, &feature.handle);
}

NVSDK_NGX_Resource_VK GetResource(const Resources::Database::Vulkan::Image& image, bool is_output)
{
   return {.Resource = {.ImageViewInfo = Sdk::GetViewInfo<NVSDK_NGX_ImageViewInfo_VK>(image)},
      .Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW,
      .ReadWrite = is_output};
}
} // namespace
#else
struct Feature
{
};
#endif

bool Init([[maybe_unused]] State& state, [[maybe_unused]] VkDevice device)
{
   Deinit(state);
   state.capabilities.initialized = true;
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch)
      return false;
   // NGX only says that it failed. Hooks::Vulkan::DeviceRequirements adds them where the device has them.
   for (const char* function : {"vkCreateCuModuleNVX", "vkGetImageViewHandleNVX", "vkCmdPushDescriptorSetKHR"})
   {
      if (dispatch->get_device_proc_addr(device, function))
         continue;
      Log::Info("SR: Vulkan DLSS not available, the device has no {}", function);
      return false;
   }
   Hooks::Scope::Guard scope;
   NVSDK_NGX_Result result = Start(*dispatch);
   if (NVSDK_NGX_FAILED(result))
   {
      Log::Info("SR: Vulkan DLSS not available (0x{:08X})", uint32_t(result));
      return false;
   }
   const auto lock = NgxSession::LockCalls();
   state.device = device;
   result = NVSDK_NGX_VULKAN_GetCapabilityParameters(&state.capabilities_params);
   if (NVSDK_NGX_FAILED(result) || !state.capabilities_params)
   {
      Log::Info("SR: Vulkan DLSS capability query failed (0x{:08X})", uint32_t(result));
      return false;
   }
   int available = 0;
   state.capabilities_params->Get(NVSDK_NGX_EParameter_SuperSampling_Available, &available);
   state.capabilities.supported = available > 0;
   state.capabilities.auto_selectable = state.capabilities.supported;
   if (state.capabilities.supported)
   {
      state.capabilities.provider_version = "NGX Vulkan";
      Log::Info("SR: Vulkan DLSS initialized");
   }
   else
   {
      int feature_result = 0;
      state.capabilities_params->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &feature_result);
      Log::Info("SR: Vulkan DLSS capability unavailable (feature result 0x{:08X})", uint32_t(feature_result));
   }
   return state.capabilities.supported;
#else
   return false;
#endif
}

void ReleaseResources(State& state)
{
   state.feature.reset();
   state.features.Clear();
}

void Deinit(State& state)
{
   ReleaseResources(state);
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   Hooks::Scope::Guard scope;
   if (state.capabilities_params)
   {
      const auto lock = NgxSession::LockCalls();
      NVSDK_NGX_VULKAN_DestroyParameters(state.capabilities_params);
   }
   if (state.device)
      Stop(state.device);
#endif
   state = {};
}

#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
namespace {
// The rest is about what it's asked for, the driver's version or the game's right to it
bool CanHeal(NVSDK_NGX_Result result)
{
   return result == NVSDK_NGX_Result_Fail || result == NVSDK_NGX_Result_FAIL_PlatformError || result == NVSDK_NGX_Result_FAIL_OutOfGPUMemory;
}
} // namespace
#endif

bool UpdateSettings([[maybe_unused]] State& state, [[maybe_unused]] VkCommandBuffer command_buffer, [[maybe_unused]] const SettingsData& settings)
{
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   if (!state.capabilities.supported)
      return false;
   if (state.settings != settings)
      ReleaseResources(state);
   state.feature = state.features.Find(command_buffer);
   if (state.feature)
      return true;
   state.settings = settings;

   auto feature = std::make_shared<Feature>();
   NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
   {
      Hooks::Scope::Guard scope;
      const auto lock = NgxSession::LockCalls();
      result = NVSDK_NGX_VULKAN_AllocateParameters(&feature->params);
      if (NVSDK_NGX_SUCCEED(result) && feature->params)
      {
         DlssCommon::ApplyRuntimeParams(feature->params, settings);
         result = CreateFeature(state, command_buffer, settings, DlssCommon::SelectPerfQualityMode(state.capabilities_params, settings), *feature);
         if (NVSDK_NGX_FAILED(result))
         {
            NVSDK_NGX_Parameter_SetUI(feature->params, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_DLSS_Hint_Render_Preset_Default);
            result = CreateFeature(state, command_buffer, settings, NVSDK_NGX_PerfQuality_Value_Balanced, *feature);
         }
      }
   }
   // Its creation is recorded there too
   Resources::Database::Vulkan::Reference(command_buffer, feature);
   if (NVSDK_NGX_FAILED(result) || !feature->handle)
   {
      state.refusal = {std::format("NGX made no feature (0x{:08X}), {}x{} to {}x{}", uint32_t(result), settings.render_width, settings.render_height, settings.output_width,
                          settings.output_height),
         CanHeal(result)};
      return false;
   }
   int quality_mode = 0, flags = 0;
   NVSDK_NGX_Parameter_GetI(feature->params, NVSDK_NGX_Parameter_PerfQualityValue, &quality_mode);
   NVSDK_NGX_Parameter_GetI(feature->params, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags);
   Log::Info("SR: Vulkan DLSS makes {}x{} from {}x{}, mode {}, flags 0x{:X}, preset {}", settings.output_width, settings.output_height, settings.render_width,
      settings.render_height, quality_mode, flags, settings.render_preset);
   state.features.Add(feature);
   state.features.Use(command_buffer);
   state.feature = std::move(feature);
   return true;
#else
   return false;
#endif
}

bool Evaluate([[maybe_unused]] State& state, [[maybe_unused]] VkCommandBuffer command_buffer,
   [[maybe_unused]] const DrawInputs<Resources::Database::Vulkan::Image>& inputs, [[maybe_unused]] const DrawParams& params)
{
#if defined(LUMA_USE_NGX) && LUMA_USE_NGX
   if (!state.feature)
      return false;
   Resources::Database::Vulkan::Reference(command_buffer, state.feature);
   NVSDK_NGX_Resource_VK color = GetResource(*inputs.source_color, false), depth = GetResource(*inputs.depth_buffer, false),
                         motion_vectors = GetResource(*inputs.motion_vectors, false), output = GetResource(*inputs.output_color, true);
   NVSDK_NGX_Resource_VK exposure = inputs.exposure ? GetResource(*inputs.exposure, false) : NVSDK_NGX_Resource_VK{};
   Hooks::Scope::Guard scope;
   const auto lock = NgxSession::LockCalls();
   // As NGX_VULKAN_EVALUATE_DLSS_EXT, which nvsdk_ngx_helpers_vk.h has. What isn't set stays zero.
   NVSDK_NGX_Parameter* const values = state.feature->params;
   NVSDK_NGX_Parameter_SetVoidPointer(values, NVSDK_NGX_Parameter_Color, &color);
   NVSDK_NGX_Parameter_SetVoidPointer(values, NVSDK_NGX_Parameter_Output, &output);
   NVSDK_NGX_Parameter_SetVoidPointer(values, NVSDK_NGX_Parameter_Depth, &depth);
   NVSDK_NGX_Parameter_SetVoidPointer(values, NVSDK_NGX_Parameter_MotionVectors, &motion_vectors);
   NVSDK_NGX_Parameter_SetVoidPointer(values, NVSDK_NGX_Parameter_ExposureTexture, inputs.exposure ? &exposure : nullptr);
   NVSDK_NGX_Parameter_SetF(values, NVSDK_NGX_Parameter_Jitter_Offset_X, params.jitter_x);
   NVSDK_NGX_Parameter_SetF(values, NVSDK_NGX_Parameter_Jitter_Offset_Y, params.jitter_y);
   NVSDK_NGX_Parameter_SetF(values, NVSDK_NGX_Parameter_MV_Scale_X, params.mvs_scale.x == 0.f ? 1.f : params.mvs_scale.x);
   NVSDK_NGX_Parameter_SetF(values, NVSDK_NGX_Parameter_MV_Scale_Y, params.mvs_scale.y == 0.f ? 1.f : params.mvs_scale.y);
   NVSDK_NGX_Parameter_SetF(values, NVSDK_NGX_Parameter_DLSS_Pre_Exposure, params.pre_exposure == 0.f ? 1.f : params.pre_exposure);
   NVSDK_NGX_Parameter_SetF(values, NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.f);
   NVSDK_NGX_Parameter_SetF(values, NVSDK_NGX_Parameter_Sharpness, 0.f);
   NVSDK_NGX_Parameter_SetI(values, NVSDK_NGX_Parameter_Reset, params.reset || !state.features.HasHistory() ? 1 : 0);
   NVSDK_NGX_Parameter_SetUI(values, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, params.render_width);
   NVSDK_NGX_Parameter_SetUI(values, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, params.render_height);
   const NVSDK_NGX_Result result = NVSDK_NGX_VULKAN_EvaluateFeature_C(command_buffer, state.feature->handle, values, nullptr);
   if (NVSDK_NGX_FAILED(result))
      state.refusal = {std::format("its evaluation failed (0x{:08X})", uint32_t(result)), CanHeal(result)};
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
} // namespace Vulkan
} // namespace SR
} // namespace Effects
} // namespace Luma
