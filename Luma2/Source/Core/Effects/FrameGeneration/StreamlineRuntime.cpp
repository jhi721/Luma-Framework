#include "Effects/FrameGeneration/StreamlineRuntime.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <DirectXMath.h>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string_view>

#include <sl_security.h>

#include "Effects/SuperResolution/DlssCommon.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace Streamline {
namespace {
std::mutex mutex;
HMODULE interposer = nullptr;
Api api;
std::optional<bool> initialized; // Empty before slInit
sl::RenderAPI initialized_api = sl::RenderAPI::eD3D12;
constexpr const wchar_t* MODULE_NAMES[] = {L"sl.common.dll", L"sl.dlss_g.dll", L"sl.reflex.dll", L"sl.pcl.dll", L"nvngx_dlssg.dll"};

void OnLog(sl::LogType type, const char* message)
{
   if (!message)
      return;
   std::string_view text = message;
   while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
      text.remove_suffix(1);
   switch (type)
   {
   case sl::LogType::eError: Log::Error("FG Streamline: {}", text); break;
   case sl::LogType::eWarn: Log::Warning("FG Streamline: {}", text); break;
   // Its info is hundreds of lines per launch (NGX's included): dropped. It's where DLSS-G says why it pauses ("window not focused").
   default: break;
   }
}

// nvngx_dlss.dll keeps Streamline's log function past Shutdown and calls it when NGX starts on the next device: a crash. For a look at
// Streamline's log in a game with one device.
bool KeepsVulkanLog()
{
#if DEVELOPMENT
   return GetEnvironmentVariableW(L"LUMA_STREAMLINE_VULKAN_LOG", nullptr, 0) != 0;
#else
   return false;
#endif
}

bool LoadInterposer(const std::filesystem::path& folder)
{
   if (HMODULE loaded = GetModuleHandleW(L"sl.interposer.dll"); loaded && loaded != interposer)
   {
      Log::Info("FG Streamline: using the game's Streamline takes precedence");
      return false;
   }
   if (interposer)
      return api.set_tags != nullptr;

   const std::filesystem::path dll = folder / L"sl.interposer.dll";
   if (!sl::security::verifyEmbeddedSignature(dll.c_str()))
   {
      Log::Warning("FG Streamline: signed sl.interposer.dll unavailable at {}", dll.string());
      return false;
   }
   interposer = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
   if (!interposer)
      return false;

   const auto find = []<typename T>(T*& target, const char* name) { target = reinterpret_cast<T*>(GetProcAddress(interposer, name)); };
   find(api.init, "slInit");
   find(api.shutdown, "slShutdown");
   find(api.set_device, "slSetD3DDevice");
   find(api.set_vulkan_info, "slSetVulkanInfo");
   find(api.is_supported, "slIsFeatureSupported");
   find(api.get_requirements, "slGetFeatureRequirements");
   find(api.upgrade, "slUpgradeInterface");
   find(api.get_feature_function, "slGetFeatureFunction");
   find(api.get_frame_token, "slGetNewFrameToken");
   find(api.set_constants, "slSetConstants");
   find(api.set_tags, "slSetTagForFrame");
   if (!api.init || !api.shutdown || !api.set_device || !api.set_vulkan_info || !api.is_supported || !api.get_requirements || !api.upgrade || !api.get_feature_function || !api.get_frame_token ||
      !api.set_constants || !api.set_tags)
   {
      Log::Warning("FG Streamline: sl.interposer.dll is missing required exports");
      api = {};
      return false;
   }
   Hooks::Scope::AddIgnoredModule(interposer);
   return true;
}

DirectX::XMMATRIX LoadMatrix(const float (&data)[16])
{
   DirectX::XMFLOAT4X4 values;
   std::memcpy(&values, data, sizeof(values));
   return DirectX::XMLoadFloat4x4(&values);
}

sl::float4x4 ToStreamlineMatrix(DirectX::FXMMATRIX matrix)
{
   DirectX::XMFLOAT4X4 values;
   DirectX::XMStoreFloat4x4(&values, matrix);
   sl::float4x4 result;
   for (uint32_t row = 0; row < 4; ++row)
      result[row] = {values.m[row][0], values.m[row][1], values.m[row][2], values.m[row][3]};
   return result;
}

sl::float3 ToStreamlineVector(DirectX::FXMVECTOR vector)
{
   return {DirectX::XMVectorGetX(vector), DirectX::XMVectorGetY(vector), DirectX::XMVectorGetZ(vector)};
}

} // namespace

bool Initialize(sl::RenderAPI render_api)
{
   std::scoped_lock lock(mutex);
   if (initialized)
      return *initialized && initialized_api == render_api;
   Hooks::Scope::Guard scope;
   const std::filesystem::path module_folder = System::Modules::GetSelfDirectory();
   const auto folder = System::Paths::GetRuntimeDirectory(L"Streamline", L"sl.interposer.dll", L"Streamline");
   const auto dlss = System::Paths::GetRuntimeDirectory(L"DLSS", L"nvngx_dlss.dll"), ray_reconstruction = System::Paths::GetRuntimeDirectory(L"DLSS", L"nvngx_dlssd.dll");
   if (!LoadInterposer(folder))
      return false;

   // If Streamline initializes NGX first, its search path also needs the DLSS SR runtime shipped next to Luma, and Ray Reconstruction's.
   const wchar_t* paths[] = {folder.c_str(), dlss.c_str(), ray_reconstruction.c_str(), module_folder.c_str()};
   const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex};
   sl::Preferences preferences;
   preferences.flags = sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging | sl::PreferenceFlags::eDisableCLStateTracking;
   if (render_api == sl::RenderAPI::eD3D12)
      preferences.flags |= sl::PreferenceFlags::eUseDXGIFactoryProxy;
   preferences.pathsToPlugins = paths;
   preferences.numPathsToPlugins = uint32_t(std::size(paths));
   preferences.featuresToLoad = features;
   preferences.numFeaturesToLoad = uint32_t(std::size(features));
   // NGX is the process's: the IDs Luma's DLSS SR starts it with
   preferences.engineVersion = SR::DlssCommon::ENGINE_VERSION;
   preferences.projectId = SR::DlssCommon::PROJECT_ID;
   preferences.renderAPI = render_api;
   if (render_api == sl::RenderAPI::eVulkan && !KeepsVulkanLog())
   {
      preferences.logLevel = sl::LogLevel::eOff;
      Log::Info("FG Streamline: its own warnings aren't logged on Vulkan");
   }
   preferences.logMessageCallback = &OnLog;
   // A failure after slInit leaves it initialized and unused: slShutdown would shut NGX down under DLSS SR
   const sl::Result result = api.init(preferences, sl::kSDKVersion);
   initialized = result == sl::Result::eOk;
   initialized_api = render_api;
   if (!*initialized)
      Log::Warning("FG Streamline: slInit failed ({})", int(result));
   IgnoreModules();
   return *initialized;
}

void Shutdown()
{
   std::scoped_lock lock(mutex);
   if (!initialized.value_or(false))
      return;
   initialized = false;
   Hooks::Scope::Guard scope;
   if (const sl::Result result = api.shutdown(); result != sl::Result::eOk)
      Log::Warning("FG Streamline: slShutdown failed ({})", int(result));
   else
      Log::Info("FG Streamline: shut down with its device");
}

sl::Result GetAdapterSupport(const sl::AdapterInfo& adapter)
{
   for (const sl::Feature feature : {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL})
   {
      if (const sl::Result result = api.is_supported(feature, adapter); result != sl::Result::eOk)
      {
         Log::Info("FG Streamline: feature {} unavailable on this adapter ({})", feature, int(result));
         return result;
      }
   }
   return sl::Result::eOk;
}

void IgnoreModules()
{
   for (const wchar_t* name : MODULE_NAMES)
      Hooks::Scope::AddIgnoredModule(GetModuleHandleW(name));
}

const Api& GetApi()
{
   return api;
}

HMODULE GetInterposer()
{
   return interposer;
}

sl::Constants BuildConstants(const FrameConstants& frame, bool reset)
{
   const DirectX::XMMATRIX projection = LoadMatrix(frame.view_to_clip);
   const DirectX::XMMATRIX view_to_world = DirectX::XMMatrixInverse(nullptr, LoadMatrix(frame.world_to_view));
   sl::Constants constants;
   constants.cameraViewToClip = ToStreamlineMatrix(projection);
   constants.clipToCameraView = ToStreamlineMatrix(DirectX::XMMatrixInverse(nullptr, projection));
   constants.clipToPrevClip = ToStreamlineMatrix(LoadMatrix(frame.clip_to_prev_clip));
   constants.prevClipToClip = ToStreamlineMatrix(LoadMatrix(frame.prev_clip_to_clip));
   constants.jitterOffset = {frame.jitter_x, frame.jitter_y};
   // Luma's SR vectors are in pixels. Streamline expects a scale that maps them to UV offsets.
   constants.mvecScale = {frame.mvs_scale.x / float(frame.render_size.x), frame.mvs_scale.y / float(frame.render_size.y)};
   constants.cameraPinholeOffset = {0.f, 0.f};
   constants.cameraPos = ToStreamlineVector(view_to_world.r[3]);
   constants.cameraRight = ToStreamlineVector(DirectX::XMVector3Normalize(view_to_world.r[0]));
   constants.cameraUp = ToStreamlineVector(DirectX::XMVector3Normalize(view_to_world.r[1]));
   constants.cameraFwd = ToStreamlineVector(DirectX::XMVector3Normalize(view_to_world.r[2]));
   constants.cameraNear = frame.near_plane;
   constants.cameraFar = frame.far_plane;
   constants.cameraFOV = frame.vert_fov > 0.f ? frame.vert_fov : 1.0472f;
   constants.cameraAspectRatio = float(frame.render_size.x) / float(frame.render_size.y);
   constants.depthInverted = frame.inverted_depth ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   constants.cameraMotionIncluded = sl::Boolean::eTrue;
   constants.motionVectors3D = sl::Boolean::eFalse;
   constants.motionVectorsJittered = frame.mvs_jittered ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   constants.reset = reset || frame.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
   return constants;
}
} // namespace Streamline
} // namespace FG
} // namespace Effects
} // namespace Luma
#endif
