#include "Effects/SuperResolution/D3D12/D3D12FfxFsr.hpp"

#include <cstdlib>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <unordered_set>

#include <dxgi1_4.h>

#include "Compatibility/DXGI/DXGIFidelityFXSpoofing.hpp"
#include "Effects/SuperResolution/FfxCommon.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
#include "FidelityFX/Fsr4Provider.hpp"
#include <ffx_api/dx12/ffx_api_dx12.h>
#include <ffx_api/ffx_api.h>
#include <ffx_api/ffx_upscale.h>
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace SR {
namespace D3D12 {
namespace FfxFsr {
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
namespace Fsr4Provider = ::FidelityFX::Fsr4Provider;

namespace {
constexpr UINT VENDOR_ID_AMD = 0x1002;
constexpr const wchar_t* FFX_LOADER_DLL = L"amd_fidelityfx_loader_dx12.dll";
constexpr const wchar_t* FFX_UPSCALER_DLL = L"amd_fidelityfx_upscaler_dx12.dll";

void FfxMessageCallback(uint32_t type, const wchar_t* message)
{
#if !DEVELOPMENT && !TEST
   if (type != FFX_API_MESSAGE_TYPE_ERROR)
      return;
#endif
   char buffer[512] = {};
   size_t converted = 0;
   wcstombs_s(&converted, buffer, message ? message : L"", sizeof(buffer) - 1);
   const std::string_view text(buffer);
   // Exposure is optional; FFX emits this warning every frame when auto-exposure is off and no exposure texture is bound.
   if (type != FFX_API_MESSAGE_TYPE_ERROR && text.find("exposure resource is null") != std::string_view::npos)
      return;
   static std::mutex seen_mutex;
   static std::unordered_set<std::string> seen;
   {
      std::scoped_lock lock(seen_mutex);
      if (!seen.emplace(text).second)
         return;
   }
   if (type == FFX_API_MESSAGE_TYPE_ERROR)
      Log::Error("SR D3D12 FSR: {}", text);
   else
      Log::Warning("SR D3D12 FSR: {}", text);
}

struct RetiredContext
{
   void* context = nullptr;
   void* fn_destroy = nullptr;
};

ComPtr<IDXGIAdapter> FindAdapterByLuid(LUID luid)
{
   ComPtr<IDXGIFactory4> factory;
   if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
      return nullptr;
   ComPtr<IDXGIAdapter1> adapter;
   if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))))
      return nullptr;
   return adapter;
}

void DestroyContext(State& state)
{
   state.context = nullptr;
   Hooks::Lifetime::D3D12::Replace(state.context_lifetime, nullptr);
}

bool SelectVersion(State& state, std::string& out_name, uint64_t& out_id)
{
   const Fsr4Provider::ScopedModel model_scope(state.model_support, state.upscaler_module, ::FidelityFX::Fsr4Model::Auto);
   const auto versions = Fsr4Provider::QueryVersions(reinterpret_cast<PfnFfxQuery>(state.fn_query), state.device.Get());

   const char want_major = state.want_fsr4 ? '4' : '3';
   for (size_t i = 0; i < versions.names.size(); ++i)
   {
      const char* name = versions.names[i];
      if (name && name[0] == want_major && name[1] == '.')
      {
         out_name = name;
         out_id = versions.ids[i];
         return true;
      }
   }
   return false;
}
} // namespace
#endif

bool Init([[maybe_unused]] State& state, [[maybe_unused]] ID3D12Device* device, bool want_fsr4)
{
   Deinit(state);
   state.want_fsr4 = want_fsr4;
   state.capabilities.initialized = true;
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   if (!device)
      return false;
   const auto folder = System::Paths::GetRuntimeDirectory(L"FidelityFXSR", FFX_UPSCALER_DLL);
   HMODULE upscaler = LoadLibraryExW((folder / FFX_UPSCALER_DLL).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
   HMODULE loader = upscaler ? LoadLibraryExW((folder / FFX_LOADER_DLL).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH) : nullptr;
   if (!loader)
   {
      if (upscaler)
         FreeLibrary(upscaler);
      Log::Info("SR: FidelityFX DX12 DLLs not found next to Luma, D3D12 FSR {} unavailable", want_fsr4 ? 4 : 3);
      return false;
   }
   Hooks::Scope::AddIgnoredModule(upscaler);
   Hooks::Scope::AddIgnoredModule(loader);
   state.upscaler_module = upscaler;
   state.loader_module = loader;
   state.device = device;
   state.fn_create_context = reinterpret_cast<void*>(GetProcAddress(loader, "ffxCreateContext"));
   state.fn_destroy_context = reinterpret_cast<void*>(GetProcAddress(loader, "ffxDestroyContext"));
   state.fn_configure = reinterpret_cast<void*>(GetProcAddress(loader, "ffxConfigure"));
   state.fn_query = reinterpret_cast<void*>(GetProcAddress(loader, "ffxQuery"));
   state.fn_dispatch = reinterpret_cast<void*>(GetProcAddress(loader, "ffxDispatch"));
   if (!state.fn_create_context || !state.fn_destroy_context || !state.fn_query || !state.fn_dispatch)
   {
      Log::Info("SR: the FidelityFX loader lacks functions, D3D12 FSR {} unavailable", want_fsr4 ? 4 : 3);
      Deinit(state);
      return false;
   }

   Hooks::Scope::Guard scope;
   const ComPtr<IDXGIAdapter> adapter = FindAdapterByLuid(device->GetAdapterLuid());
   DXGI_ADAPTER_DESC adapter_desc = {};
   const bool is_amd = adapter && SUCCEEDED(adapter->GetDesc(&adapter_desc)) && adapter_desc.VendorId == VENDOR_ID_AMD;
   state.capabilities.auto_selectable = !want_fsr4 || is_amd;
   if (want_fsr4)
   {
      Fsr4Provider::SetAdapter(state.model_support, upscaler, device, adapter_desc);
      if (!is_amd && adapter && state.model_support.forced_models == 0)
         state.spoof_amd = Compatibility::FidelityFX::Spoofing::Init(adapter.Get());
   }

   const Compatibility::FidelityFX::Spoofing::Scope spoofing(state.spoof_amd ? upscaler : nullptr);
   std::string version_name;
   uint64_t version_id = 0;
   if (!SelectVersion(state, version_name, version_id))
   {
      Log::Info("SR: no FSR {} upscaler available on this GPU for D3D12", want_fsr4 ? 4 : 3);
      return false;
   }
   if (want_fsr4)
      state.capabilities.fsr4_supported_models = Fsr4Provider::ProbeModels(state.model_support, upscaler, reinterpret_cast<PfnFfxQuery>(state.fn_query), device);
   state.version_id = version_id;
   state.capabilities.supported = true;
   state.capabilities.min_resolution = 32;
   state.capabilities.provider_version = version_name;
   Log::Info("SR: D3D12 FSR {} initialized{}", version_name, (want_fsr4 && state.spoof_amd) ? " (AMD GPU spoofed)" : "");
   return true;
#else
   return false;
#endif
}

void ReleaseResources([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   DestroyContext(state);
#endif
}

void Deinit([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   DestroyContext(state);
   if (state.loader_module)
   {
      Hooks::Scope::RemoveIgnoredModule(state.loader_module);
      FreeLibrary(state.loader_module);
      state.loader_module = nullptr;
   }
   if (state.upscaler_module)
   {
      Hooks::Scope::RemoveIgnoredModule(state.upscaler_module);
      FreeLibrary(state.upscaler_module);
      state.upscaler_module = nullptr;
   }
#endif
   state.device.Reset();
   state.fn_create_context = nullptr;
   state.fn_destroy_context = nullptr;
   state.fn_configure = nullptr;
   state.fn_query = nullptr;
   state.fn_dispatch = nullptr;
   state.model_support = {};
   state.spoof_amd = false;
   state.version_id = 0;
   state.capabilities = {};
   state.settings = {};
}

bool UpdateSettings([[maybe_unused]] State& state, [[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] const SettingsData& settings)
{
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   if (!command_list || !state.capabilities.supported || !state.device)
      return false;
   if (state.context && state.settings == settings)
      return true;

   Hooks::Scope::Guard scope;
   DestroyContext(state);

   ffxCreateContextDescUpscale desc = {};
   FfxCommon::SetCreateValues(desc, settings);
   desc.fpMessage = FfxMessageCallback;

   ffxCreateBackendDX12Desc backend = {};
   backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
   backend.device = state.device.Get();
   desc.header.pNext = &backend.header;

   ffxCreateContextDescUpscaleVersion api_ver = {};
   api_ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
   api_ver.version = FFX_UPSCALER_VERSION;
   backend.header.pNext = &api_ver.header;

   const auto selected = Fsr4Provider::ResolveModel(state.model_support, settings.fsr4_model);
   ffxOverrideVersion override_ver = {};
   override_ver.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
   override_ver.versionId = selected.version_id ? selected.version_id : state.version_id;
   if (override_ver.versionId != 0)
      api_ver.header.pNext = &override_ver.header;

   auto create_fn = reinterpret_cast<PfnFfxCreateContext>(state.fn_create_context);
   auto query_fn = reinterpret_cast<PfnFfxQuery>(state.fn_query);
   const auto ret = [&] {
      const Compatibility::FidelityFX::Spoofing::Scope spoofing(state.spoof_amd ? state.upscaler_module : nullptr);
      const Fsr4Provider::ScopedModel model_scope(state.model_support, state.upscaler_module, selected.model);
      return create_fn(&state.context, &desc.header, nullptr);
   }();
   if (ret != FFX_API_RETURN_OK)
   {
      state.refusal = {std::format("it made no context ({}), {}", ret, FormatSizes(settings)), FfxCommon::CanHeal(ret)};
      state.context = nullptr;
      return false;
   }

   auto* retired = new RetiredContext{state.context, state.fn_destroy_context};
   ComPtr<IUnknown> holder;
   holder.Attach(Hooks::Lifetime::CreateStateHolder(retired, nullptr, [](void* p, const void*) {
      auto* r = static_cast<RetiredContext*>(p);
      if (r->context && r->fn_destroy)
      {
         Hooks::Scope::Guard scope;
         reinterpret_cast<PfnFfxDestroyContext>(r->fn_destroy)(&r->context, nullptr);
      }
      delete r;
   }));
   Hooks::Lifetime::D3D12::Replace(state.context_lifetime, std::move(holder));

   state.phase_count = 16;
   ffxQueryDescUpscaleGetJitterPhaseCount phase = {};
   phase.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
   phase.renderWidth = settings.render_width;
   phase.displayWidth = settings.output_width;
   phase.pOutPhaseCount = &state.phase_count;
   query_fn(&state.context, &phase.header);

   state.settings = settings;
   return true;
#else
   return false;
#endif
}

bool Evaluate([[maybe_unused]] State& state, [[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] const DrawInputs<ID3D12Resource>& inputs,
   [[maybe_unused]] const DrawParams& params)
{
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   if (!state.capabilities.supported || !state.context || !command_list || !inputs.source_color || !inputs.output_color || !inputs.depth_buffer ||
      !inputs.motion_vectors)
      return false;
   Hooks::Lifetime::D3D12::Reference(command_list, state.context_lifetime);
   Hooks::Scope::Guard scope;
   if (!state.want_fsr4 && state.fn_configure)
   {
      float velocity = params.fsr_velocity_factor;
      ffxConfigureDescUpscaleKeyValue kv = {};
      kv.header.type = FFX_API_CONFIGURE_DESC_TYPE_UPSCALE_KEYVALUE;
      kv.key = FFX_API_CONFIGURE_UPSCALE_KEY_FVELOCITYFACTOR;
      kv.ptr = &velocity;
      reinterpret_cast<PfnFfxConfigure>(state.fn_configure)(&state.context, &kv.header);
   }

   ffxDispatchDescUpscale dispatch = {};
   FfxCommon::SetDispatchValues(dispatch, state.settings, params);
   dispatch.commandList = command_list;
   dispatch.color = ffxApiGetResourceDX12(inputs.source_color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
   dispatch.depth = ffxApiGetResourceDX12(inputs.depth_buffer, FFX_API_RESOURCE_STATE_COMPUTE_READ);
   dispatch.motionVectors = ffxApiGetResourceDX12(inputs.motion_vectors, FFX_API_RESOURCE_STATE_COMPUTE_READ);
   ID3D12Resource* exposure_resource = inputs.exposure;
   // FFX 4.x requires an exposure texture when auto-exposure is off; supply a neutral 1x1 R32_FLOAT for games without one.
   if (!exposure_resource && !state.settings.auto_exposure && state.device)
   {
      // 1 (neutral), cleared when it's created, then in NON_PIXEL_SHADER_RESOURCE. Shared by FSR 3 and 4.
      constexpr uint64_t NEUTRAL_EXPOSURE = "sr_neutral_exposure"_h;
      using Resources::Allocator::Usage;
      const std::optional<Resources::Allocator::D3D12::Texture> neutral = Resources::Allocator::D3D12::Acquire(state.device.Get(), NEUTRAL_EXPOSURE,
         {.name = "SR neutral exposure", .width = 1, .height = 1, .format = DXGI_FORMAT_R32_FLOAT, .usage = Usage::ShaderRead | Usage::RenderTarget},
         D3D12_RESOURCE_STATE_RENDER_TARGET);
      if (neutral && neutral->created)
      {
         const FLOAT one[4] = {1.f, 1.f, 1.f, 1.f};
         command_list->ClearRenderTargetView(neutral->rtv, one, 0, nullptr);
         D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
         barrier.Transition = {neutral->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
         command_list->ResourceBarrier(1, &barrier);
         Resources::Allocator::D3D12::SetState(state.device.Get(), NEUTRAL_EXPOSURE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      }
      exposure_resource = neutral ? Resources::Allocator::D3D12::Reference(command_list, state.device.Get(), NEUTRAL_EXPOSURE) : nullptr;
   }
   if (exposure_resource)
      dispatch.exposure = ffxApiGetResourceDX12(exposure_resource, FFX_API_RESOURCE_STATE_COMPUTE_READ);
   if (inputs.bias_mask)
      dispatch.reactive = ffxApiGetResourceDX12(inputs.bias_mask, FFX_API_RESOURCE_STATE_COMPUTE_READ);
   if (inputs.transparency_alpha)
      dispatch.transparencyAndComposition = ffxApiGetResourceDX12(inputs.transparency_alpha, FFX_API_RESOURCE_STATE_COMPUTE_READ);
   dispatch.output = ffxApiGetResourceDX12(inputs.output_color, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);

   const ffxReturnCode_t ret = reinterpret_cast<PfnFfxDispatch>(state.fn_dispatch)(&state.context, &dispatch.header);
   if (ret != FFX_API_RETURN_OK)
   {
      state.refusal = {std::format("its execution failed ({})", ret), FfxCommon::CanHeal(ret)};
   }
   return ret == FFX_API_RETURN_OK;
#else
   return false;
#endif
}

int GetJitterPhases(const State& state)
{
   return state.phase_count;
}
} // namespace FfxFsr
} // namespace D3D12
} // namespace SR
} // namespace Effects
} // namespace Luma
