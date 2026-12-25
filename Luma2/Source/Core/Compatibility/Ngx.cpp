#include "Compatibility/CompatibilityInternal.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

#include <d3d11.h>
#include <d3d12.h>
#include <intrin.h>
#include <wrl/client.h>

// The bundled ABI is also used in builds without a managed NGX provider.
#define NGX_ENABLE_DEPRECATED_SHUTDOWN
#include "../../../../Source/External/NGX/nvsdk_ngx.h"
#undef NGX_ENABLE_DEPRECATED_SHUTDOWN
#include "Effects/SuperResolution/NgxUsers.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxApi.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxSession.hpp"

#include "Compatibility/ModuleHooks.hpp"
#include "Compatibility/Vulkan/VulkanCompatibility.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Compatibility {
namespace Ngx {
namespace {
using Result = NVSDK_NGX_Result;
using Parameters = NVSDK_NGX_Parameter;
using Handle = NVSDK_NGX_Handle;
using Feature = NVSDK_NGX_Feature;
constexpr auto SUCCESS = NVSDK_NGX_Result_Success;
constexpr auto FLAGS = NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags;
constexpr auto PRE_EXPOSURE = NVSDK_NGX_Parameter_DLSS_Pre_Exposure;
constexpr std::array PRESETS = {
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
   NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality,
};
constexpr std::array RESOURCES = {
   NVSDK_NGX_Parameter_Color,
   NVSDK_NGX_Parameter_Output,
   NVSDK_NGX_Parameter_Depth,
   NVSDK_NGX_Parameter_MotionVectors,
   NVSDK_NGX_Parameter_ExposureTexture,
   NVSDK_NGX_Parameter_TransparencyMask,
   NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
};

std::atomic<bool> hooked = false;
std::atomic<bool> vulkan_hooked = false;
std::atomic<bool> logged_hdr_override = false;

// A parameter block can be reused across features. Only change fields we can restore.
template <typename T, size_t N>
struct Changes
{
   Parameters& params;
   std::array<std::pair<const char*, T>, N> saved = {};
   size_t count = 0;

   void Set(const char* key, T original, T replacement)
   {
      if (replacement == original)
         return;
      saved[count++] = {key, original};
      params.Set(key, replacement);
   }

   ~Changes()
   {
      while (count)
      {
         const auto& [key, value] = saved[--count];
         params.Set(key, value);
      }
   }
};

Result CreateSuperSampling(Parameters& params, Handle** out, auto&& create)
{
   Changes<int, 1> flags{params};
   Changes<unsigned int, PRESETS.size()> presets{params};
   const auto hdr = GetForceHdr();
   const auto exposure = GetForceAutoExposure();
   int original = 0;
   int updated = 0;
   if ((hdr || exposure) && params.Get(FLAGS, &original) == SUCCESS)
   {
      updated = original;
      if (hdr)
         updated = *hdr ? updated | NVSDK_NGX_DLSS_Feature_Flags_IsHDR : updated & ~NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
      if (exposure)
         updated = *exposure ? updated | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure : updated & ~NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
      flags.Set(FLAGS, original, updated);
   }
   if (const auto preset = GetForceRenderPreset())
   {
      for (const char* key : PRESETS)
      {
         unsigned int value = 0;
         if (params.Get(key, &value) == SUCCESS)
            presets.Set(key, value, *preset);
      }
   }
   const Result result = create();
   if (result == SUCCESS && *out && flags.count && ((original ^ updated) & NVSDK_NGX_DLSS_Feature_Flags_IsHDR))
   {
      RecordHdrOverride();
      if (!logged_hdr_override.exchange(true, std::memory_order_relaxed))
         Log::Info("Compatibility NGX: DLSS created with flags 0x{:X} -> 0x{:X}", original, updated);
   }
   return result;
}

// Luma's mirrors in place of the game's resources, while it lives
template <typename Resource, auto FindMirror>
struct Mirrors
{
   static constexpr bool ANY_BLOCK = false;
   Changes<Resource*, RESOURCES.size()> changes;

   Mirrors(Parameters& params, const void*) : changes{params}
   {
      if (!ShouldMirrorResources())
         return;
      for (const char* key : RESOURCES)
      {
         Resource* value = nullptr;
         if (params.Get(key, &value) == SUCCESS && value)
            if (auto* mirror = static_cast<Resource*>(FindMirror(value)))
               changes.Set(key, value, mirror);
      }
   }
};

// The upgraded images with their real formats, while it lives
struct RealFormats
{
   // A block Luma doesn't know would leave the wrong format in. They're all NGX's own allocations, none is really const.
   static constexpr bool ANY_BLOCK = true;
   Changes<void*, RESOURCES.size()> changes;
   std::array<NVSDK_NGX_Resource_VK, RESOURCES.size()> copies;

   RealFormats(Parameters& params, VkCommandBuffer command_buffer) : changes{params}
   {
      for (const char* key : RESOURCES)
      {
         void* value = nullptr;
         if (params.Get(key, &value) != SUCCESS || !value)
            continue;
         NVSDK_NGX_Resource_VK& copy = copies[changes.count];
         copy = *static_cast<const NVSDK_NGX_Resource_VK*>(value);
         NVSDK_NGX_ImageViewInfo_VK& view = copy.Resource.ImageViewInfo;
         if (copy.Type == NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW && Compatibility::Vulkan::CorrectFormat(command_buffer, view.Image, view.Format))
            changes.Set(key, value, &copy);
      }
   }
};

template <typename Resources>
Result EvaluateSuperSampling(Parameters& params, auto* context, auto&& evaluate)
{
   const Resources resources(params, context);
   if (resources.changes.count)
      RecordMirroredResource(resources.changes.count);
   Changes<float, 1> exposure{params};
   if (const auto override_value = GetForcePreExposure())
   {
      float value = 0;
      if (params.Get(PRE_EXPOSURE, &value) == SUCCESS)
         exposure.Set(PRE_EXPOSURE, value, *override_value);
   }
   RecordSrCall();
   return evaluate();
}

Microsoft::WRL::ComPtr<ID3D11Device> GetDevice(ID3D11DeviceContext* context)
{
   Microsoft::WRL::ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   return device;
}

Microsoft::WRL::ComPtr<ID3D12Device> GetDevice(ID3D12GraphicsCommandList* list)
{
   Microsoft::WRL::ComPtr<ID3D12Device> device;
   if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))))
      device.Reset();
   return device;
}

struct VulkanDevice
{
   VkDevice handle = VK_NULL_HANDLE;

   VkDevice Get() const { return handle; }

   explicit operator bool() const { return handle != VK_NULL_HANDLE; }
};

VulkanDevice GetDevice(VkCommandBuffer command_buffer)
{
   const auto dispatch = Hooks::Vulkan::FindDevice(command_buffer);
   return {dispatch ? dispatch->device : VK_NULL_HANDLE};
}

// Luma's own users of the API's NGX, which ends for them too when the game shuts it down
template <Effects::SR::NgxUsers::Users& USERS>
struct LumaUsers
{
   static std::unique_lock<std::mutex> Lock() { return std::unique_lock(USERS.mutex); }

   static bool HasAny() { return USERS.count != 0; }

   static void OnKept(const void*) {} // NGX has references to the device
};

struct LumaVulkanUsers
{
   static std::unique_lock<std::mutex> Lock() { return Effects::SR::Vulkan::NgxSession::LockCalls(); }

   static bool HasAny() { return Effects::SR::Vulkan::NgxSession::HasUsers(); }

   static void OnKept(VkDevice device) { Effects::SR::Vulkan::NgxSession::SetStarted(device); }
};

// VkCommandBuffer and VkDevice are pointers too
template <typename Context, typename Device, typename Resources, typename OwnUsers>
struct Adapter
{
   using CreateFn = Result(NVSDK_CONV*)(Context*, Feature, Parameters*, Handle**);
   using EvaluateFn = Result(NVSDK_CONV*)(Context*, const Handle*, const Parameters*, PFN_NVSDK_NGX_ProgressCallback);
   inline static CreateFn create = nullptr;
   inline static EvaluateFn evaluate = nullptr;
   inline static Result(NVSDK_CONV* release)(Handle*) = nullptr;
   inline static Result(NVSDK_CONV* shutdown)() = nullptr;
   // The driver's export also writes how many devices are left: the header doesn't tell, and NGX's SDK, linked into the game, unloads the library at 0
   using ShutdownDeviceFn = Result(NVSDK_CONV*)(Device*, uint32_t* remaining);
   inline static ShutdownDeviceFn shutdown_device = nullptr;
   using GetParametersFn = Result(NVSDK_CONV*)(Parameters**);
   inline static GetParametersFn allocate_parameters = nullptr;
   inline static GetParametersFn get_capability_parameters = nullptr;
   inline static GetParametersFn get_parameters = nullptr;

   struct Instance
   {
      Device* device;
      Parameters* params;
   };

   // Borrowed identities only. Never hold this lock across a driver or SDK call.
   inline static std::mutex mutex;
   inline static std::unordered_map<const Handle*, Instance> instances;
   // The game or a plugin uses NGX
   inline static std::atomic<bool> game_session = false;

   static Result NVSDK_CONV Create(Context* context, Feature feature, Parameters* params, Handle** out)
   {
      return CreateFor(context, feature, params, out, _ReturnAddress(), [&] { return create(context, feature, params, out); });
   }

   static Result CreateFor(Context* context, Feature feature, Parameters* params, Handle** out, const void* caller, auto&& forward)
   {
      const bool sr = feature == NVSDK_NGX_Feature_SuperSampling;
      const bool fg = feature == NVSDK_NGX_Feature_FrameGeneration;
      const bool native = (sr || fg) && context && params && out && !Hooks::Scope::IsActive() && IsGameCaller(caller);
      decltype(GetDevice(context)) device;
      if (native)
      {
         Hooks::Scope::Guard scope;
         device = GetDevice(context);
      }
      const Result result = device && sr ? CreateSuperSampling(*params, out, forward) : forward();
      if (result != SUCCESS || !out || !*out)
         return result;

      // Reused handles must lose their previous ownership even for unrelated features.
      {
         std::scoped_lock lock(mutex);
         if (device && sr && release)
            instances.insert_or_assign(*out, Instance{device.Get(), params});
         else
            instances.erase(*out);
      }
      if (device && fg)
      {
         RecordFgCall();
         RecordNativeFgActive("DLSS-G (NGX)");
      }
      return result;
   }

   static Result NVSDK_CONV Evaluate(Context* context, const Handle* handle, const Parameters* params, PFN_NVSDK_NGX_ProgressCallback callback)
   {
      const auto forward = [&] { return evaluate(context, handle, params, callback); };
      if (!context || !params || !handle || Hooks::Scope::IsActive())
         return forward();
      Instance instance = {};
      {
         std::scoped_lock lock(mutex);
         if (const auto it = instances.find(handle); it != instances.end())
            instance = it->second;
      }
      // Evaluation accepts const parameters. Only the same mutable block seen at creation can be edited.
      decltype(GetDevice(context)) device;
      if (!instance.params || (params != instance.params && !Resources::ANY_BLOCK))
         return forward();
      {
         Hooks::Scope::Guard scope;
         device = GetDevice(context);
      }
      if (device.Get() != instance.device)
         return forward();
      return EvaluateSuperSampling<Resources>(const_cast<Parameters&>(*params), context, forward);
   }

   static Result NVSDK_CONV Release(Handle* handle)
   {
      const auto result = release(handle);
      if (result == SUCCESS)
      {
         std::scoped_lock lock(mutex);
         instances.erase(handle);
      }
      return result;
   }

   static Result NVSDK_CONV Shutdown()
   {
      return End(_ReturnAddress(), nullptr, [] { return shutdown(); });
   }

   static Result NVSDK_CONV ShutdownDevice(Device* device, uint32_t* remaining)
   {
      bool forwarded = false;
      const Result result = End(_ReturnAddress(), device, [&] {
         forwarded = true;
         return shutdown_device(device, remaining);
      });
      if (!forwarded && remaining)
         *remaining = 1; // Luma's
      return result;
   }

   // Without a device it's all of them. While Luma uses NGX too, the game's shutdown only ends the game's part: Luma's last user does the rest.
   static Result End(const void* caller, Device* device, auto&& forward)
   {
      const bool by_luma = Hooks::Scope::IsActive() || Hooks::Scope::IsIgnoredCaller(caller);
      std::unique_lock<std::mutex> luma_lock;
      if (!by_luma)
         luma_lock = OwnUsers::Lock();
      const bool kept = !by_luma && OwnUsers::HasAny();
      if (kept)
         Log::Info("Compatibility NGX: the game shuts it down, and it goes on for Luma");
      const Result result = kept ? SUCCESS : forward();
      if (result != SUCCESS)
         return result;
      if (!by_luma)
         game_session = false;
      if (kept && device)
         OwnUsers::OnKept(device);
      std::scoped_lock lock(mutex);
      std::erase_if(instances, [&](const auto& item) {
         if (device && item.second.device != device)
            return false;
         if (kept)
            OwnUsers::OnKept(item.second.device);
         return true;
      });
      return result;
   }

   // Nothing works without parameters from one of these, so a game or plugin that started NGX is known before its first feature
   static Result RecordSession(Result result)
   {
      if (result == SUCCESS && !Hooks::Scope::IsActive())
         game_session = true;
      return result;
   }

   static Result NVSDK_CONV AllocateParameters(Parameters** out) { return RecordSession(allocate_parameters(out)); }

   static Result NVSDK_CONV GetCapabilityParameters(Parameters** out) { return RecordSession(get_capability_parameters(out)); }

   static Result NVSDK_CONV GetParameters(Parameters** out) { return RecordSession(get_parameters(out)); }
};

using D11 = Adapter<ID3D11DeviceContext, ID3D11Device, Mirrors<ID3D11Resource, D3D11::FindMirrorResource>, LumaUsers<Effects::SR::NgxUsers::d3d11>>;
using D12 = Adapter<ID3D12GraphicsCommandList, ID3D12Device, Mirrors<ID3D12Resource, D3D12::FindMirrorResource>, LumaUsers<Effects::SR::NgxUsers::d3d12>>;
using Vk = Adapter<VkCommandBuffer_T, VkDevice_T, RealFormats, LumaVulkanUsers>;

decltype(&NVSDK_NGX_VULKAN_CreateFeature1) create_vulkan_feature1 = nullptr;

Result NVSDK_CONV CreateVulkanFeature1(VkDevice device, VkCommandBuffer command_buffer, Feature feature, Parameters* params, Handle** out)
{
   return Vk::CreateFor(command_buffer, feature, params, out, _ReturnAddress(), [&] { return create_vulkan_feature1(device, command_buffer, feature, params, out); });
}

void HookVulkan(void* base)
{
   if (vulkan_hooked.exchange(true, std::memory_order_acq_rel))
      return;
   // The driver's one library, for the game and for Luma: the last to shut NGX down unloads it, and the hooks with it
   HMODULE pinned = nullptr;
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, static_cast<LPCWSTR>(base), &pinned);
   ModuleHooks hooks(base);
   hooks.Add<decltype(Vk::create)>("NVSDK_NGX_VULKAN_CreateFeature", &Vk::Create, Vk::create);
   hooks.Add("NVSDK_NGX_VULKAN_CreateFeature1", &CreateVulkanFeature1, create_vulkan_feature1);
   hooks.Add<decltype(Vk::evaluate)>("NVSDK_NGX_VULKAN_EvaluateFeature", &Vk::Evaluate, Vk::evaluate);
   hooks.Add<decltype(Vk::release)>("NVSDK_NGX_VULKAN_ReleaseFeature", &Vk::Release, Vk::release);
   hooks.Add<decltype(Vk::shutdown)>("NVSDK_NGX_VULKAN_Shutdown", &Vk::Shutdown, Vk::shutdown);
   hooks.Add<decltype(Vk::shutdown_device)>("NVSDK_NGX_VULKAN_Shutdown1", &Vk::ShutdownDevice, Vk::shutdown_device);
   hooks.Add("NVSDK_NGX_VULKAN_AllocateParameters", &Vk::AllocateParameters, Vk::allocate_parameters);
   hooks.Add("NVSDK_NGX_VULKAN_GetCapabilityParameters", &Vk::GetCapabilityParameters, Vk::get_capability_parameters);
   hooks.Add("NVSDK_NGX_VULKAN_GetParameters", &Vk::GetParameters, Vk::get_parameters);
   if (const size_t declared = hooks.Declare())
   {
      MarkNgxHooked();
      Log::Info("Compatibility: declared {} Vulkan NGX exports in _nvngx.dll", declared);
   }
}
} // namespace

void WatchVulkan()
{
   if (HMODULE ngx = GetModuleHandleW(L"_nvngx.dll"))
      HookVulkan(ngx);
}

bool HasGameD3D11Session()
{
   return D11::game_session;
}

bool HasGameD3D12Session()
{
   return D12::game_session;
}

bool HasGameVulkanSession()
{
   return Vk::game_session;
}

void OnModuleLoaded(std::wstring_view name, void* base)
{
   if (!base || !Utils::Strings::EqualsIgnoreCase(name, L"_nvngx.dll"))
      return;
   // Also when it's Luma that loads it: the game gets the same one later. A game can load it before it has a device.
   const bool by_luma = Hooks::Scope::IsActive();
   if (by_luma ? Hooks::GetVulkanDeviceCount() != 0 : GetModuleHandleW(L"vulkan-1.dll") != nullptr)
      HookVulkan(base);
   if (by_luma)
      return;
   if (hooked.exchange(true, std::memory_order_acq_rel))
      return;

   ModuleHooks hooks(base);
   hooks.Add<decltype(&NVSDK_NGX_D3D11_CreateFeature)>("NVSDK_NGX_D3D11_CreateFeature", &D11::Create, D11::create);
   hooks.Add<decltype(&NVSDK_NGX_D3D11_EvaluateFeature)>("NVSDK_NGX_D3D11_EvaluateFeature", &D11::Evaluate, D11::evaluate);
   hooks.Add<decltype(&NVSDK_NGX_D3D11_ReleaseFeature)>("NVSDK_NGX_D3D11_ReleaseFeature", &D11::Release, D11::release);
   hooks.Add<decltype(&NVSDK_NGX_D3D11_Shutdown)>("NVSDK_NGX_D3D11_Shutdown", &D11::Shutdown, D11::shutdown);
   hooks.Add<decltype(D11::shutdown_device)>("NVSDK_NGX_D3D11_Shutdown1", &D11::ShutdownDevice, D11::shutdown_device);
   hooks.Add("NVSDK_NGX_D3D11_AllocateParameters", &D11::AllocateParameters, D11::allocate_parameters);
   hooks.Add("NVSDK_NGX_D3D11_GetCapabilityParameters", &D11::GetCapabilityParameters, D11::get_capability_parameters);
   hooks.Add("NVSDK_NGX_D3D11_GetParameters", &D11::GetParameters, D11::get_parameters);
   hooks.Add<decltype(&NVSDK_NGX_D3D12_CreateFeature)>("NVSDK_NGX_D3D12_CreateFeature", &D12::Create, D12::create);
   hooks.Add<decltype(&NVSDK_NGX_D3D12_EvaluateFeature)>("NVSDK_NGX_D3D12_EvaluateFeature", &D12::Evaluate, D12::evaluate);
   hooks.Add<decltype(&NVSDK_NGX_D3D12_ReleaseFeature)>("NVSDK_NGX_D3D12_ReleaseFeature", &D12::Release, D12::release);
   hooks.Add<decltype(&NVSDK_NGX_D3D12_Shutdown)>("NVSDK_NGX_D3D12_Shutdown", &D12::Shutdown, D12::shutdown);
   hooks.Add<decltype(D12::shutdown_device)>("NVSDK_NGX_D3D12_Shutdown1", &D12::ShutdownDevice, D12::shutdown_device);
   hooks.Add("NVSDK_NGX_D3D12_AllocateParameters", &D12::AllocateParameters, D12::allocate_parameters);
   hooks.Add("NVSDK_NGX_D3D12_GetCapabilityParameters", &D12::GetCapabilityParameters, D12::get_capability_parameters);
   hooks.Add("NVSDK_NGX_D3D12_GetParameters", &D12::GetParameters, D12::get_parameters);
   if (const size_t declared = hooks.Declare())
   {
      MarkNgxHooked();
      Log::Info("Compatibility: declared {} NGX exports in _nvngx.dll", declared);
   }
}
} // namespace Ngx
} // namespace Compatibility
} // namespace Luma
