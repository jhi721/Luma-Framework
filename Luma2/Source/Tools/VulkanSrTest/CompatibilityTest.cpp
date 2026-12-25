// What Luma does to the calls of a Vulkan game's own NGX, XeSS, FidelityFX and Streamline, with fakes of these libraries, and that D3D12 games still get
// Luma's mirrors. No Vulkan or D3D call is made, so it needs no GPU lock. Exit code: the failures.

#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include <Windows.h>
#include <d3d12.h>

#include "../../../../Source/External/FidelityFX/ffx_api/ffx_api.h"
#include "../../../../Source/External/FidelityFX/ffx_api/ffx_upscale.h"
#include "../../../../Source/External/NGX/nvsdk_ngx.h"
#include "../../../../Source/External/XeSS/inc/xess/xess_d3d12.h"
#include "../../../External/Streamline/include/sl.h"
#include "../../../External/Streamline/include/sl_dlss_g.h"

#include "Compatibility/CompatibilityInternal.hpp"
#include "Compatibility/CompatibilityKeys.hpp"
#include "Compatibility/CompatibilityModule.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12Streamline.hpp"
#include "Effects/SuperResolution/NgxUsers.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxApi.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxSession.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "System/Modules.hpp"

// After Luma's headers, which choose what vulkan.h has
#include "../../../../Source/External/XeSS/inc/xess/xess_vk.h"

using namespace Luma;

namespace {
constexpr VkFormat GAME_FORMAT = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat REAL_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
const VkImage UPGRADED = VkImage(uintptr_t(0x100));
const VkImage PLAIN = VkImage(uintptr_t(0x200));

using Exports = std::map<std::string, void*>;
Exports ngx, xess, ffx_provider, ffx_loader, ffx_d3d12, streamline, luma_streamline; // Their addresses are the modules'
std::map<void*, void*> detours;
int scope_depth = 0;
bool ignored_caller = false;
uint32_t vulkan_devices = 0;
int32_t force_hdr = 0;
bool mirror_resources = true;
int d3d12_original = 0, d3d12_mirror = 0;
std::string warnings;
std::span<const Settings::Compatibility::Rule> rules;
int failures = 0;

const auto device_dispatch = std::make_shared<Hooks::Vulkan::DeviceDispatch>();
int command_buffer_object = 0;
const VkCommandBuffer command_buffer = reinterpret_cast<VkCommandBuffer>(&command_buffer_object);

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

// The export as the game calls it: through Luma's detour, if there's one
template <typename Function>
Function* Export(Exports& module, const char* name, Function*)
{
   void* address = module.at(name);
   const auto found = detours.find(address);
   return reinterpret_cast<Function*>(found != detours.end() ? found->second : address);
}

#define CALL(module, name, fake) Export(module, name, &fake)

// ---- NGX ----

struct Parameters : NVSDK_NGX_Parameter
{
   std::map<std::string, std::variant<unsigned long long, float, double, unsigned int, int, ID3D11Resource*, ID3D12Resource*, void*>> values;

   template <typename T>
   NVSDK_NGX_Result Read(const char* name, T* out) const
   {
      const auto found = values.find(name);
      if (found == values.end() || !std::holds_alternative<T>(found->second))
         return NVSDK_NGX_Result_FAIL_UnsupportedParameter;
      *out = std::get<T>(found->second);
      return NVSDK_NGX_Result_Success;
   }

   void Set(const char* name, unsigned long long value) override { values[name] = value; }

   void Set(const char* name, float value) override { values[name] = value; }

   void Set(const char* name, double value) override { values[name] = value; }

   void Set(const char* name, unsigned int value) override { values[name] = value; }

   void Set(const char* name, int value) override { values[name] = value; }

   void Set(const char* name, ID3D11Resource* value) override { values[name] = value; }

   void Set(const char* name, ID3D12Resource* value) override { values[name] = value; }

   void Set(const char* name, void* value) override { values[name] = value; }

   NVSDK_NGX_Result Get(const char* name, unsigned long long* out) const override { return Read(name, out); }

   NVSDK_NGX_Result Get(const char* name, float* out) const override { return Read(name, out); }

   NVSDK_NGX_Result Get(const char* name, double* out) const override { return Read(name, out); }

   NVSDK_NGX_Result Get(const char* name, unsigned int* out) const override { return Read(name, out); }

   NVSDK_NGX_Result Get(const char* name, int* out) const override { return Read(name, out); }

   NVSDK_NGX_Result Get(const char* name, ID3D11Resource** out) const override { return Read(name, out); }

   NVSDK_NGX_Result Get(const char* name, ID3D12Resource** out) const override { return Read(name, out); }

   NVSDK_NGX_Result Get(const char* name, void** out) const override { return Read(name, out); }

   void Reset() override { values.clear(); }
};

Parameters allocated;
int ngx_handle = 0;
int ngx_flags = 0;
VkFormat ngx_color = VK_FORMAT_UNDEFINED, ngx_motion = VK_FORMAT_UNDEFINED;

NVSDK_NGX_Result NVSDK_CONV NgxAllocate(NVSDK_NGX_Parameter** out)
{
   *out = &allocated;
   return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result NVSDK_CONV NgxCreate1(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out)
{
   params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &ngx_flags);
   *out = reinterpret_cast<NVSDK_NGX_Handle*>(&ngx_handle);
   return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result NVSDK_CONV NgxCreate(VkCommandBuffer commands, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out)
{
   return NgxCreate1(nullptr, commands, feature, params, out);
}

NVSDK_NGX_Result NVSDK_CONV NgxEvaluate(VkCommandBuffer, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter* params, PFN_NVSDK_NGX_ProgressCallback)
{
   const auto get = [&](const char* name) {
      void* resource = nullptr;
      params->Get(name, &resource);
      return resource ? static_cast<const NVSDK_NGX_Resource_VK*>(resource)->Resource.ImageViewInfo.Format : VK_FORMAT_UNDEFINED;
   };
   ngx_color = get(NVSDK_NGX_Parameter_Color);
   ngx_motion = get(NVSDK_NGX_Parameter_MotionVectors);
   return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result NVSDK_CONV NgxRelease(NVSDK_NGX_Handle*)
{
   return NVSDK_NGX_Result_Success;
}

int ngx_shutdowns = 0;

// As the driver's: how many devices are left goes into a second argument, without a check
NVSDK_NGX_Result NVSDK_CONV NgxShutdownDevice(VkDevice, uint32_t* remaining)
{
   ngx_shutdowns++;
   *remaining = 0;
   return NVSDK_NGX_Result_Success;
}

// Another function for each API: the hooks are told apart by the address
template <int API>
NVSDK_NGX_Result NVSDK_CONV NgxD3DAllocate(NVSDK_NGX_Parameter** out)
{
   ngx_flags = API;
   return NgxAllocate(out);
}

template <int API, typename Device>
NVSDK_NGX_Result NVSDK_CONV NgxD3DShutdownDevice(Device*, uint32_t* remaining)
{
   ngx_flags = API;
   ngx_shutdowns++;
   *remaining = 0;
   return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Resource_VK GetNgxResource(VkImage image)
{
   NVSDK_NGX_Resource_VK resource = {};
   resource.Resource.ImageViewInfo.Image = image;
   resource.Resource.ImageViewInfo.Format = GAME_FORMAT;
   resource.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
   return resource;
}

void TestNgx()
{
   const auto create = CALL(ngx, "NVSDK_NGX_VULKAN_CreateFeature", NgxCreate);
   const auto create1 = CALL(ngx, "NVSDK_NGX_VULKAN_CreateFeature1", NgxCreate1);
   const auto evaluate = CALL(ngx, "NVSDK_NGX_VULKAN_EvaluateFeature", NgxEvaluate);
   const auto shutdown = CALL(ngx, "NVSDK_NGX_VULKAN_Shutdown1", NgxShutdownDevice);
   const auto allocate = CALL(ngx, "NVSDK_NGX_VULKAN_AllocateParameters", NgxAllocate);
   Check(create != &NgxCreate && create1 != &NgxCreate1 && evaluate != &NgxEvaluate, "NGX: hooked, though Luma loaded it");

   NVSDK_NGX_Parameter* params = nullptr;
   {
      const Hooks::Scope::Guard scope;
      allocate(&params);
   }
   Check(!Compatibility::HasGameVulkanNgx(), "NGX: Luma's own use isn't the game's");
   allocate(&params);
   Check(Compatibility::HasGameVulkanNgx(), "NGX: the game's is known before its first feature");

   NVSDK_NGX_Resource_VK color = GetNgxResource(UPGRADED), motion = GetNgxResource(PLAIN);
   void* const color_pointer = &color;
   params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, 8);
   params->Set(NVSDK_NGX_Parameter_Color, color_pointer);
   params->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<void*>(&motion));
   NVSDK_NGX_Handle* handle = nullptr;
   create(command_buffer, NVSDK_NGX_Feature_SuperSampling, params, &handle);
   Check(ngx_flags == 8, "NGX: the game's flags without an override");
   force_hdr = 2;
   create1(nullptr, command_buffer, NVSDK_NGX_Feature_SuperSampling, params, &handle);
   int flags = 0;
   params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags);
   Check(ngx_flags == (8 | NVSDK_NGX_DLSS_Feature_Flags_IsHDR) && flags == 8, "NGX: the HDR override, only during the call");
   force_hdr = 0;

   const Compatibility::Status before = Compatibility::GetStatus();
   evaluate(command_buffer, handle, params, nullptr);
   void* restored = nullptr;
   params->Get(NVSDK_NGX_Parameter_Color, &restored);
   Check(ngx_color == REAL_FORMAT && ngx_motion == GAME_FORMAT, "NGX: the real format of the upgraded image only");
   Check(restored == color_pointer && color.Resource.ImageViewInfo.Format == GAME_FORMAT, "NGX: the game's parameters are as they were");
   const Compatibility::Status after = Compatibility::GetStatus();
   Check(after.sr_calls == before.sr_calls + 1 && after.mirrored_resources == before.mirrored_resources + 1, "NGX: counted");

   Parameters other = allocated;
   evaluate(command_buffer, handle, &other, nullptr);
   Check(ngx_color == REAL_FORMAT, "NGX: another parameter block than the feature's");
   {
      const Hooks::Scope::Guard scope;
      evaluate(command_buffer, handle, params, nullptr);
   }
   Check(ngx_color == GAME_FORMAT, "NGX: Luma's own calls pass untouched");
   Check(!Compatibility::HasNativeFg(), "no frame generation yet");
   uint32_t remaining = 0;
   {
      const Hooks::Scope::Guard scope;
      shutdown(nullptr, &remaining);
   }
   Check(Compatibility::HasGameVulkanNgx(), "NGX: Luma's shutdown doesn't end the game's use");
   shutdown(device_dispatch->device, &remaining);
   Check(!Compatibility::HasGameVulkanNgx(), "NGX: the game's shutdown does");
   evaluate(command_buffer, handle, params, nullptr);
   Check(ngx_color == GAME_FORMAT, "NGX: a feature from before the shutdown is forgotten");
}

// The game shuts NGX down, and Luma's users still need it
void TestNgxShutdown()
{
   namespace Session = Effects::SR::Vulkan::NgxSession;
   const auto allocate = CALL(ngx, "NVSDK_NGX_VULKAN_AllocateParameters", NgxAllocate);
   const auto shutdown = CALL(ngx, "NVSDK_NGX_VULKAN_Shutdown1", NgxShutdownDevice);
   const VkDevice device = device_dispatch->device;
   NVSDK_NGX_Parameter* params = nullptr;
   Session::AddUser(device);
   Session::SetStarted(device);
   allocate(&params);
   ngx_shutdowns = 0;
   uint32_t remaining = 0;
   Check(shutdown(device, &remaining) == NVSDK_NGX_Result_Success && ngx_shutdowns == 0, "NGX: the game's shutdown leaves it to Luma's users");
   Check(remaining == 1, "NGX: and the game's SDK is told that one is left, or it unloads the library");
   Check(!Compatibility::HasGameVulkanNgx() && Session::RemoveUser(device), "NGX: whose last one shuts it down then");
   Session::AddUser(device);
   ignored_caller = true;
   shutdown(device, &remaining);
   ignored_caller = false;
   Check(ngx_shutdowns == 1, "NGX: that of a library Luma uses passes");
   Session::RemoveUser(device);
   remaining = 1;
   shutdown(device, &remaining);
   Check(ngx_shutdowns == 2 && remaining == 0, "NGX: without Luma's users the game's shutdown is one");

   const auto test = [](auto allocate, auto shutdown, auto* device, Effects::SR::NgxUsers::Users& users, bool (*has_game)(), const std::string& name) {
      NVSDK_NGX_Parameter* params = nullptr;
      ngx_shutdowns = 0;
      const bool before = has_game();
      allocate(&params);
      Check(!before && has_game(), (name + "the game's use is known").c_str());
      users.count = 1;
      uint32_t remaining = 0;
      Check(shutdown(device, &remaining) == NVSDK_NGX_Result_Success && ngx_shutdowns == 0 && remaining == 1 && !has_game(), (name + "the game's shutdown leaves it to Luma's users").c_str());
      users.count = 0;
      allocate(&params);
      shutdown(device, &remaining);
      Check(ngx_shutdowns == 1 && remaining == 0 && !has_game(), (name + "without them it is one").c_str());
   };
   test(CALL(ngx, "NVSDK_NGX_D3D11_AllocateParameters", NgxD3DAllocate<11>), Export(ngx, "NVSDK_NGX_D3D11_Shutdown1", &NgxD3DShutdownDevice<11, ID3D11Device>), reinterpret_cast<ID3D11Device*>(&ngx_handle),
      Effects::SR::NgxUsers::d3d11, &Compatibility::HasGameD3D11Ngx, "NGX on D3D11: ");
   test(CALL(ngx, "NVSDK_NGX_D3D12_AllocateParameters", NgxD3DAllocate<12>), Export(ngx, "NVSDK_NGX_D3D12_Shutdown1", &NgxD3DShutdownDevice<12, ID3D12Device>), reinterpret_cast<ID3D12Device*>(&ngx_handle),
      Effects::SR::NgxUsers::d3d12, &Compatibility::HasGameD3D12Ngx, "NGX on D3D12: ");
}

// ---- Luma's DLSS-G on D3D12, whose Streamline is a user of NGX that never ends ----

sl::Result SlLumaSetDevice(void*)
{
   return sl::Result::eOk;
}

// The last function of ID3D12Device, the only one that is called
LUID* STDMETHODCALLTYPE GetAdapterLuid(ID3D12Device*, LUID* luid)
{
   *luid = {};
   return luid;
}

void TestNgxOfDlssG()
{
   namespace Streamline = Effects::FG::D3D12::Streamline;
   std::array<void*, 44> functions = {};
   functions.back() = reinterpret_cast<void*>(&GetAdapterLuid);
   void** object = functions.data();
   auto* const device = reinterpret_cast<ID3D12Device*>(&object);
   const auto allocate = CALL(ngx, "NVSDK_NGX_D3D12_AllocateParameters", NgxD3DAllocate<12>);
   const auto shutdown = Export(ngx, "NVSDK_NGX_D3D12_Shutdown1", &NgxD3DShutdownDevice<12, ID3D12Device>);
   NVSDK_NGX_Parameter* params = nullptr;
   uint32_t remaining = 0;
   ngx_shutdowns = 0;
   Check(Streamline::Start(device) && Streamline::Start(device) && Effects::SR::NgxUsers::d3d12.count == 1, "NGX: DLSS-G is one user of it on D3D12");
   allocate(&params);
   shutdown(device, &remaining);
   Check(ngx_shutdowns == 0 && remaining == 1, "NGX: the game's shutdown leaves it to DLSS-G");
}

// ---- XeSS ----

uint32_t xess_flags = 0;
VkFormat xess_color = VK_FORMAT_UNDEFINED, xess_output = VK_FORMAT_UNDEFINED, xess_depth = VK_FORMAT_UNDEFINED;

xess_result_t XessInit(xess_context_handle_t, const xess_vk_init_params_t* params)
{
   xess_flags = params->initFlags;
   return XESS_RESULT_SUCCESS;
}

xess_result_t XessExecute(xess_context_handle_t, VkCommandBuffer, const xess_vk_execute_params_t* params)
{
   xess_color = params->colorTexture.format;
   xess_output = params->outputTexture.format;
   xess_depth = params->depthTexture.format;
   return XESS_RESULT_SUCCESS;
}

void TestXess()
{
   const auto init = CALL(xess, "xessVKInit", XessInit);
   const auto execute = CALL(xess, "xessVKExecute", XessExecute);
   xess_vk_init_params_t init_params = {};
   init_params.initFlags = XESS_INIT_FLAG_LDR_INPUT_COLOR;
   force_hdr = 2;
   init(nullptr, &init_params);
   force_hdr = 0;
   Check(xess_flags == 0 && init_params.initFlags == XESS_INIT_FLAG_LDR_INPUT_COLOR, "XeSS: the HDR override, in a copy");
   xess_vk_execute_params_t params = {};
   params.colorTexture.image = params.outputTexture.image = UPGRADED;
   params.colorTexture.format = params.outputTexture.format = GAME_FORMAT;
   params.depthTexture.image = PLAIN;
   params.depthTexture.format = VK_FORMAT_D32_SFLOAT;
   execute(nullptr, command_buffer, &params);
   Check(xess_color == REAL_FORMAT && xess_output == REAL_FORMAT && xess_depth == VK_FORMAT_D32_SFLOAT, "XeSS: the real formats of the upgraded images only");
   Check(params.colorTexture.format == GAME_FORMAT, "XeSS: the game's parameters are as they were");
}

ID3D12Resource* xess_d3d12_color = nullptr;

xess_result_t XessD3D12Execute(xess_context_handle_t, ID3D12GraphicsCommandList*, const xess_d3d12_execute_params_t* params)
{
   xess_d3d12_color = params->pColorTexture;
   return XESS_RESULT_SUCCESS;
}

// ---- FidelityFX ----

uint32_t ffx_flags = 0, ffx_color = 0, ffx_depth = 0;

ffxReturnCode_t FfxCreate(ffxContext* context, ffxApiHeader* desc, const ffxAllocationCallbacks*)
{
   if (desc->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE)
      ffx_flags = reinterpret_cast<ffxCreateContextDescUpscale*>(desc)->flags;
   *context = &ffx_flags;
   return FFX_API_RETURN_OK;
}

ffxReturnCode_t FfxConfigure(ffxContext*, const ffxApiHeader*)
{
   return FFX_API_RETURN_OK;
}

ffxReturnCode_t FfxDispatch(ffxContext*, const ffxApiHeader* desc)
{
   const auto& upscale = *reinterpret_cast<const ffxDispatchDescUpscale*>(desc);
   ffx_color = upscale.color.description.format;
   ffx_depth = upscale.depth.description.format;
   return FFX_API_RETURN_OK;
}

// Another address than the loader's: the hooks are told apart by it
ffxReturnCode_t FfxProviderDispatch(ffxContext* context, const ffxApiHeader* desc)
{
   return FfxDispatch(context, desc) + 0u;
}

void TestFfx()
{
   Check(CALL(ffx_provider, "ffxDispatch", FfxProviderDispatch) == &FfxProviderDispatch, "FSR: a provider behind the loader isn't hooked again");
   ffxContext context = nullptr;
   ffxCreateContextDescUpscale create = {};
   create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
   force_hdr = 2;
   CALL(ffx_loader, "ffxCreateContext", FfxCreate)(&context, &create.header, nullptr);
   force_hdr = 0;
   Check(ffx_flags == FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE && create.flags == 0, "FSR: the HDR override, only during the call");
   ffxDispatchDescUpscale dispatch = {};
   dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
   dispatch.commandList = command_buffer;
   dispatch.color.resource = reinterpret_cast<void*>(UPGRADED);
   dispatch.color.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
   dispatch.color.description.format = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
   dispatch.depth = dispatch.color;
   dispatch.depth.resource = reinterpret_cast<void*>(PLAIN);
   CALL(ffx_loader, "ffxDispatch", FfxDispatch)(&context, &dispatch.header);
   Check(ffx_color == FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT && ffx_depth == FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, "FSR: the real format of the upgraded image only");
   Check(dispatch.color.description.format == FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, "FSR: the game's parameters are as they were");
}

void* ffx_d3d12_color = nullptr;

ffxReturnCode_t FfxD3D12Dispatch(ffxContext*, const ffxApiHeader* desc)
{
   ffx_d3d12_color = reinterpret_cast<const ffxDispatchDescUpscale*>(desc)->color.resource;
   return FFX_API_RETURN_OK;
}

// The same files' D3D12 half
void TestD3D12()
{
   xess_d3d12_execute_params_t xess_params = {};
   xess_params.pColorTexture = reinterpret_cast<ID3D12Resource*>(&d3d12_original);
   ffxDispatchDescUpscale ffx_params = {};
   ffx_params.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
   ffx_params.color.resource = &d3d12_original;
   ffxContext context = nullptr;
   for (const bool mirrors : {true, false})
   {
      mirror_resources = mirrors;
      void* const wanted = mirrors ? &d3d12_mirror : &d3d12_original;
      CALL(xess, "xessD3D12Execute", XessD3D12Execute)(nullptr, nullptr, &xess_params);
      Check(xess_d3d12_color == wanted, mirrors ? "XeSS on D3D12: the mirror" : "XeSS on D3D12: the game's resource with the setting off");
      CALL(ffx_d3d12, "ffxDispatch", FfxD3D12Dispatch)(&context, &ffx_params.header);
      Check(ffx_d3d12_color == wanted, mirrors ? "FSR on D3D12: the mirror" : "FSR on D3D12: the game's resource with the setting off");
   }
}

// ---- Streamline ----

uint32_t sl_format = 0;

sl::Result SlInit(const sl::Preferences&, uint64_t)
{
   return sl::Result::eOk;
}

sl::Result SlLumaInit(const sl::Preferences& preferences, uint64_t version)
{
   return version == UINT64_MAX ? sl::Result::eErrorInvalidParameter : SlInit(preferences, version);
}

sl::Result SlShutdown()
{
   return sl::Result::eOk;
}

uint32_t sl_luma_shutdowns = 0;

sl::Result SlLumaShutdown()
{
   sl_luma_shutdowns++;
   return sl::Result::eOk;
}

sl::Result SlSetTag(const sl::ViewportHandle&, const sl::ResourceTag* tags, uint32_t, sl::CommandBuffer*)
{
   sl_format = tags[0].resource->nativeFormat;
   return sl::Result::eOk;
}

uint32_t sl_luma_format = 0;

sl::Result SlLumaSetTag(const sl::ViewportHandle&, const sl::ResourceTag* tags, uint32_t, sl::CommandBuffer*)
{
   sl_luma_format = tags[0].resource->nativeFormat;
   return sl::Result::eOk;
}

sl::Result SlSetDlssGOptions(const sl::ViewportHandle&, const sl::DLSSGOptions&)
{
   return sl::Result::eOk;
}

sl::Result SlGetFeatureFunction(sl::Feature, const char*, void*& function)
{
   function = reinterpret_cast<void*>(&SlSetDlssGOptions);
   return sl::Result::eOk;
}

sl::Result SlLumaGetFeatureFunction(sl::Feature feature, const char*, void*& function)
{
   function = feature == sl::kFeatureDLSS_G ? reinterpret_cast<void*>(&SlSetDlssGOptions) : nullptr;
   return sl::Result::eOk;
}

void TestStreamline()
{
   const auto init = CALL(streamline, "slInit", SlInit);
   const auto luma_init = CALL(luma_streamline, "slInit", SlLumaInit);
   const auto luma_shutdown = CALL(luma_streamline, "slShutdown", SlLumaShutdown);
   const auto luma_set_tag = CALL(luma_streamline, "slSetTag", SlLumaSetTag);
   const auto luma_get_function = CALL(luma_streamline, "slGetFeatureFunction", SlLumaGetFeatureFunction);
   sl::Resource resource(sl::ResourceType::eTex2d, reinterpret_cast<void*>(UPGRADED));
   resource.nativeFormat = GAME_FORMAT;
   const sl::Extent extent = {};
   const sl::ResourceTag tag(&resource, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilPresent, &extent);
   void* function = nullptr;
   sl::Preferences preferences;
   preferences.renderAPI = sl::RenderAPI::eVulkan;
   {
      const Hooks::Scope::Guard scope;
      luma_init(preferences, 0);
   }
   Check(!Compatibility::HasGameStreamline() && warnings.empty(), "Streamline: Luma's own isn't the game's");
   luma_init(preferences, 0);
   Check(Compatibility::HasGameStreamline() && warnings.contains("Luma's sl.interposer.dll"), "Streamline: the game that gets Luma's is logged");
   luma_set_tag(sl::ViewportHandle(0), &tag, 1, command_buffer);
   Check(sl_luma_format == REAL_FORMAT && resource.nativeFormat == GAME_FORMAT, "Streamline: the real format for the game's tags through Luma's");
   luma_get_function(sl::kFeatureDLSS_G, "slDLSSGSetOptions", function);
   Check(function && function != reinterpret_cast<void*>(&SlSetDlssGOptions), "Streamline: the game's DLSS-G options are seen through Luma's");
   {
      const Hooks::Scope::Guard scope;
      luma_set_tag(sl::ViewportHandle(0), &tag, 1, command_buffer);
      luma_get_function(sl::kFeatureDLSS_G, "slDLSSGSetOptions", function);
      luma_shutdown();
   }
   Check(sl_luma_format == GAME_FORMAT && function == reinterpret_cast<void*>(&SlSetDlssGOptions), "Streamline: Luma's own calls are left alone");
   Check(Compatibility::HasGameStreamline() && sl_luma_shutdowns == 1, "Streamline: Luma's own shutdown doesn't end the game's");
   luma_shutdown();
   Check(!Compatibility::HasGameStreamline() && sl_luma_shutdowns == 2, "Streamline: the game's shutdown through Luma's ends it");
   init(preferences, 0);
   CALL(streamline, "slShutdown", SlShutdown)();
   Check(!Compatibility::HasGameStreamline(), "Streamline: the game's shutdown ends it");
   init(preferences, 0);
   Check(Compatibility::HasGameStreamline(), "Streamline: the game started it");

   const auto set_tag = CALL(streamline, "slSetTag", SlSetTag);
   set_tag(sl::ViewportHandle(0), &tag, 1, command_buffer);
   Check(sl_format == REAL_FORMAT && resource.nativeFormat == GAME_FORMAT, "Streamline: the real format, only during the call");
   sl_format = 0;
   set_tag(sl::ViewportHandle(0), &tag, 1, nullptr);
   Check(sl_format == REAL_FORMAT, "Streamline: without a command buffer, on the only device");

   CALL(streamline, "slGetFeatureFunction", SlGetFeatureFunction)(sl::kFeatureDLSS_G, "slDLSSGSetOptions", function);
   sl::DLSSGOptions options;
   const auto set_options = reinterpret_cast<PFun_slDLSSGSetOptions*>(function);
   set_options(sl::ViewportHandle(0), options);
   Check(!Compatibility::HasNativeFg(), "Streamline: DLSS-G off isn't frame generation");
   options.mode = sl::DLSSGMode::eOn;
   set_options(sl::ViewportHandle(0), options);
   Check(Compatibility::HasNativeFg() && Compatibility::GetStatus().native_fg_provider == "DLSS-G (Streamline)", "Streamline: the game's DLSS-G");
}
} // namespace

// ---- What the Compatibility files use of the rest of Luma ----

namespace Luma {
void Log::Write(Level level, std::string_view message)
{
   if (level >= Level::Warning)
      warnings += message;
}

void* System::Modules::FindExport(HMODULE module, const char* name)
{
   const Exports& exports = *reinterpret_cast<const Exports*>(module);
   const auto found = exports.find(name);
   return found != exports.end() ? found->second : nullptr;
}

bool Settings::Register(std::span<const Setting>, Kind)
{
   return true;
}

void Settings::Compatibility::Register(std::span<const Rule> added)
{
   rules = added;
}

bool Settings::IsEnabled()
{
   return true;
}

std::optional<Settings::Value> Settings::GetValue(std::string_view key)
{
   if (key == Luma::Compatibility::Keys::COMPATIBILITY_FORCE_HDR.key)
      return Value(force_hdr);
   if (key == Luma::Compatibility::Keys::COMPATIBILITY_MIRROR_RESOURCES.key)
      return Value(mirror_resources);
   return std::nullopt;
}

namespace Hooks {
void Declare(std::span<const Hook> hooks)
{
   for (const Hook& hook : hooks)
   {
      void* address = std::get<AddressTarget>(hook.target).address;
      *hook.original = address;
      detours[address] = hook.detour;
   }
}

uint32_t GetVulkanDeviceCount()
{
   return vulkan_devices;
}

uint32_t DeviceProxy::GetCount()
{
   return 0;
}

Scope::Guard::Guard()
{
   scope_depth++;
}

Scope::Guard::~Guard()
{
   scope_depth--;
}

bool Scope::IsActive()
{
   return scope_depth != 0;
}

bool Scope::IsIgnoredCaller(const void*)
{
   return ignored_caller;
}

std::shared_ptr<Vulkan::DeviceDispatch> Vulkan::FindDevice(const void* handle)
{
   return handle == command_buffer ? device_dispatch : nullptr;
}

std::vector<std::shared_ptr<Vulkan::DeviceDispatch>> Vulkan::GetDevices()
{
   return {device_dispatch};
}
} // namespace Hooks

namespace Effects::FG::Streamline {
bool Initialize(sl::RenderAPI)
{
   return true;
}

sl::Result GetAdapterSupport(const sl::AdapterInfo&)
{
   return sl::Result::eOk;
}

void IgnoreModules() {}

const Api& GetApi()
{
   static const Api api = {.set_device = &SlLumaSetDevice};
   return api;
}
} // namespace Effects::FG::Streamline

VkFormat Resources::Upgrade::Vulkan::GetRealFormat(const DeviceDispatch&, VkImage image)
{
   return image == UPGRADED ? REAL_FORMAT : VK_FORMAT_UNDEFINED;
}

void* Compatibility::D3D11::FindMirrorResource(void*)
{
   return nullptr;
}

void* Compatibility::D3D12::FindMirrorResource(void* resource)
{
   return resource == &d3d12_original ? &d3d12_mirror : nullptr;
}
} // namespace Luma

// Which user of NGX shuts it down on Vulkan, and that no device gets it after one that was destroyed without that
void TestNgxSession(bool game_uses_ngx)
{
   namespace Session = Effects::SR::Vulkan::NgxSession;
   const auto start = [](VkDevice device) {
      const bool added = Session::AddUser(device);
      if (added)
         Session::SetStarted(device);
      return added;
   };
   const VkDevice first = reinterpret_cast<VkDevice>(uintptr_t(0x10)), second = reinterpret_cast<VkDevice>(uintptr_t(0x20));
   if (game_uses_ngx)
   {
      Check(start(first) && !Session::RemoveUser(first), "NGX: Luma's last user leaves it to the game");
      Check(start(first) && !Session::RemoveUser(first), "NGX: the device that still lives gets it again");
      Session::OnDestroyDevice(second);
      Check(start(second) && !Session::RemoveUser(second), "NGX: the end of a device that didn't use it changes nothing");
      // The game's shutdown, on a device of its own while Luma uses NGX on another: NGX keeps its objects
      start(first);
      const VkDevice third = reinterpret_cast<VkDevice>(uintptr_t(0x30));
      uint32_t remaining = 0;
      CALL(ngx, "NVSDK_NGX_VULKAN_Shutdown1", NgxShutdownDevice)(third, &remaining);
      Session::RemoveUser(first);
      Session::OnDestroyDevice(third);
      Check(!Session::AddUser(second) && !Session::AddUser(first), "NGX: refused after a destroyed device it wasn't shut down for");
      return;
   }
   for (int i = 0; i < 2; i++)
   {
      Check(start(first) && start(first) && !Session::RemoveUser(first) && Session::RemoveUser(first), "NGX: the last of a device's two users shuts it down");
      Session::OnDestroyDevice(first);
   }
   Check(start(first) && start(second) && !Session::RemoveUser(first) && Session::RemoveUser(second), "NGX: another device's user keeps it");
   Session::OnDestroyDevice(second);
   Session::OnDestroyDevice(first);
   Check(start(first) && Session::AddUser(second) && !Session::RemoveUser(second), "NGX: a device it didn't start on, while another has it");
   Session::OnDestroyDevice(second);
   Check(start(second) && !Session::RemoveUser(second) && Session::RemoveUser(first), "NGX: whose end doesn't take it from the others");
   Session::OnDestroyDevice(second);
   Session::OnDestroyDevice(first);
   Check(!Session::RemoveUser(first), "NGX: only a user shuts it down");
}

int main()
{
   device_dispatch->device = reinterpret_cast<VkDevice>(&command_buffer_object);
   ngx = {{"NVSDK_NGX_VULKAN_CreateFeature", reinterpret_cast<void*>(&NgxCreate)}, {"NVSDK_NGX_VULKAN_CreateFeature1", reinterpret_cast<void*>(&NgxCreate1)}, {"NVSDK_NGX_VULKAN_EvaluateFeature", reinterpret_cast<void*>(&NgxEvaluate)},
      {"NVSDK_NGX_VULKAN_ReleaseFeature", reinterpret_cast<void*>(&NgxRelease)}, {"NVSDK_NGX_VULKAN_Shutdown1", reinterpret_cast<void*>(&NgxShutdownDevice)}, {"NVSDK_NGX_VULKAN_AllocateParameters", reinterpret_cast<void*>(&NgxAllocate)},
      {"NVSDK_NGX_D3D11_AllocateParameters", reinterpret_cast<void*>(&NgxD3DAllocate<11>)}, {"NVSDK_NGX_D3D11_Shutdown1", reinterpret_cast<void*>(&NgxD3DShutdownDevice<11, ID3D11Device>)},
      {"NVSDK_NGX_D3D12_AllocateParameters", reinterpret_cast<void*>(&NgxD3DAllocate<12>)}, {"NVSDK_NGX_D3D12_Shutdown1", reinterpret_cast<void*>(&NgxD3DShutdownDevice<12, ID3D12Device>)}};
   xess = {{"xessVKInit", reinterpret_cast<void*>(&XessInit)}, {"xessVKExecute", reinterpret_cast<void*>(&XessExecute)}, {"xessD3D12Execute", reinterpret_cast<void*>(&XessD3D12Execute)}};
   ffx_loader = {{"ffxCreateContext", reinterpret_cast<void*>(&FfxCreate)}, {"ffxConfigure", reinterpret_cast<void*>(&FfxConfigure)}, {"ffxDispatch", reinterpret_cast<void*>(&FfxDispatch)}};
   ffx_d3d12 = {{"ffxDispatch", reinterpret_cast<void*>(&FfxD3D12Dispatch)}};
   ffx_provider = {{"ffxDispatch", reinterpret_cast<void*>(&FfxProviderDispatch)}};
   streamline = {{"slInit", reinterpret_cast<void*>(&SlInit)}, {"slShutdown", reinterpret_cast<void*>(&SlShutdown)}, {"slSetTag", reinterpret_cast<void*>(&SlSetTag)}, {"slGetFeatureFunction", reinterpret_cast<void*>(&SlGetFeatureFunction)}};
   luma_streamline = {{"slInit", reinterpret_cast<void*>(&SlLumaInit)}, {"slShutdown", reinterpret_cast<void*>(&SlLumaShutdown)}, {"slSetTag", reinterpret_cast<void*>(&SlLumaSetTag)}, {"slGetFeatureFunction", reinterpret_cast<void*>(&SlLumaGetFeatureFunction)}};

   Compatibility::Register();
   Compatibility::Start();
   const auto is_ruled = [] { return rules.size() == 1 && rules[0].check().has_value(); };
   Check(!is_ruled(), "the mirrors' setting applies without a Vulkan device");
   {
      const Hooks::Scope::Guard scope;
      Compatibility::OnModuleLoaded(L"_nvngx.dll", &ngx);
      Check(detours.empty(), "NGX: not hooked when Luma loads it in a D3D game");
      vulkan_devices = 1;
      Compatibility::OnModuleLoaded(L"_nvngx.dll", &ngx);
      Compatibility::OnModuleLoaded(L"sl.interposer.dll", &luma_streamline);
      Compatibility::OnModuleLoaded(L"libxess.dll", &xess);
   }
   Check(is_ruled(), "the mirrors' setting says why it can't be changed on Vulkan");
   Check(!detours.contains(xess.at("xessVKInit")), "XeSS: Luma's own library isn't hooked");
   Compatibility::OnModuleLoaded(L"_nvngx.dll", &ngx);
   Compatibility::OnModuleLoaded(L"libxess.dll", &xess);
   Compatibility::OnModuleLoaded(L"amd_fidelityfx_loader_vk.dll", &ffx_loader);
   Compatibility::OnModuleLoaded(L"amd_fidelityfx_loader_dx12.dll", &ffx_d3d12);
   Compatibility::OnModuleLoaded(L"amd_fidelityfx_upscaler_vk.dll", &ffx_provider);
   Compatibility::OnModuleLoaded(L"sl.interposer.dll", &streamline);
   TestNgx();
   TestNgxShutdown();
   TestNgxOfDlssG();
   TestNgxSession(false);
   TestXess();
   TestFfx();
   TestStreamline();
   TestNgxSession(true);
   TestD3D12();
   const Compatibility::Status status = Compatibility::GetStatus();
   Check(status.ngx_hooked && status.xess_hooked && status.ffx_hooked && status.streamline_hooked, "the status has all four");
   std::printf("%d failures\n", failures);
   return failures;
}
