#include "Effects/SuperResolution/D3D12/D3D12XeSS.hpp"

#include <filesystem>
#include <format>

#include <dxgi1_4.h>

#include "Effects/SuperResolution/XeSSCommon.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
#include <xess/xess_d3d12.h>
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace SR {
namespace D3D12 {
namespace XeSS {
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
namespace {
using XeSSCommon::Failed;
constexpr UINT VENDOR_ID_INTEL = 0x8086;
constexpr const wchar_t* XESS_DLL = L"libxess.dll";

bool IsIntelAdapter(ID3D12Device* device)
{
   ComPtr<IDXGIFactory4> factory;
   ComPtr<IDXGIAdapter1> adapter;
   DXGI_ADAPTER_DESC1 desc = {};
   return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
      SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == VENDOR_ID_INTEL;
}

// Replaces the state's: the command lists that use the old one keep it until they've executed
bool CreateContext(State& state)
{
   struct RetiredXeSS
   {
      void* context = nullptr;
      void* fn_destroy = nullptr;
   };

   Hooks::Scope::Guard scope;
   void* context = nullptr;
   const xess_result_t res =
      reinterpret_cast<decltype(&xessD3D12CreateContext)>(state.fn_create_context)(state.device.Get(), reinterpret_cast<xess_context_handle_t*>(&context));
   if (Failed(res))
   {
      state.refusal = {std::format("it made no context ({})", int(res)), XeSSCommon::CanHeal(res)};
      return false;
   }
   ComPtr<IUnknown> holder;
   holder.Attach(Hooks::Lifetime::CreateStateHolder(new RetiredXeSS{context, state.fn_destroy_context}, nullptr, [](void* p, const void*) {
      auto* r = static_cast<RetiredXeSS*>(p);
      if (r->context && r->fn_destroy)
      {
         Hooks::Scope::Guard guard;
         reinterpret_cast<decltype(&xessDestroyContext)>(r->fn_destroy)(static_cast<xess_context_handle_t>(r->context));
      }
      delete r;
   }));
   Hooks::Lifetime::D3D12::Replace(state.context_lifetime, std::move(holder));
   state.context = context;
   return true;
}
} // namespace
#endif

bool Init([[maybe_unused]] State& state, [[maybe_unused]] ID3D12Device* device)
{
   Deinit(state);
   state.capabilities.initialized = true;
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
   if (!device)
      return false;
   const auto folder = System::Paths::GetRuntimeDirectory(L"XeSS", XESS_DLL);
   HMODULE mod = LoadLibraryExW((folder / XESS_DLL).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
   if (!mod)
   {
      Log::Info("SR: libxess.dll not found next to Luma, D3D12 XeSS unavailable");
      return false;
   }
   Hooks::Scope::AddIgnoredModule(mod);
   state.module = mod;
   state.device = device;
   state.fn_create_context = reinterpret_cast<void*>(GetProcAddress(mod, "xessD3D12CreateContext"));
   const auto get_version = reinterpret_cast<decltype(&xessGetVersion)>(GetProcAddress(mod, "xessGetVersion"));
   state.fn_init_12 = reinterpret_cast<void*>(GetProcAddress(mod, "xessD3D12Init"));
   state.fn_execute_12 = reinterpret_cast<void*>(GetProcAddress(mod, "xessD3D12Execute"));
   state.fn_destroy_context = reinterpret_cast<void*>(GetProcAddress(mod, "xessDestroyContext"));
   state.fn_get_optimal = reinterpret_cast<void*>(GetProcAddress(mod, "xessGetOptimalInputResolution"));
   state.fn_set_velocity_scale = reinterpret_cast<void*>(GetProcAddress(mod, "xessSetVelocityScale"));
   state.fn_set_exposure_multiplier = reinterpret_cast<void*>(GetProcAddress(mod, "xessSetExposureMultiplier"));
   if (!state.fn_create_context || !get_version || !state.fn_init_12 || !state.fn_execute_12 || !state.fn_destroy_context || !state.fn_get_optimal ||
      !state.fn_set_velocity_scale || !state.fn_set_exposure_multiplier)
   {
      Deinit(state);
      return false;
   }
   if (!CreateContext(state))
   {
      Log::Error("SR: D3D12 XeSS isn't available, {}", state.refusal->reason);
      Deinit(state);
      return false;
   }
   xess_version_t ver = {};
   get_version(&ver);
   state.capabilities.supported = true;
   state.capabilities.auto_selectable = IsIntelAdapter(device);
   state.capabilities.min_resolution = 32;
   state.capabilities.provider_version = std::format("{}.{}.{} (DX12)", ver.major, ver.minor, ver.patch);
   Log::Info("SR: D3D12 XeSS {} initialized", state.capabilities.provider_version);
   return true;
#else
   return false;
#endif
}

void ReleaseResources(State& state)
{
   state.context = nullptr;
   state.context_initialized = false;
   Hooks::Lifetime::D3D12::Replace(state.context_lifetime, nullptr);
}

void Deinit([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
   state.context = nullptr;
   Hooks::Lifetime::D3D12::Replace(state.context_lifetime, nullptr);
   if (state.module)
   {
      Hooks::Scope::RemoveIgnoredModule(state.module);
      FreeLibrary(state.module);
      state.module = nullptr;
   }
#endif
   state.device.Reset();
   state.context_initialized = false;
   state.exposure_texture = false;
   state.responsive_mask = false;
   state.capabilities = {};
   state.settings = {};
}

#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
namespace {
bool InitContext(State& state, const SettingsData& settings, bool exposure_texture, bool responsive_mask)
{
   Hooks::Scope::Guard scope;
   // Re-initializing XeSS in place while the GPU uses it is unsafe: a fresh context is created and the old one retired by fence
   if ((state.context_initialized || !state.context) && !CreateContext(state))
      return false;
   state.context_initialized = false;

   const xess_2d_t output_res = {.x = settings.output_width, .y = settings.output_height};
   const xess_quality_settings_t quality =
      XeSSCommon::SelectQuality(reinterpret_cast<decltype(&xessGetOptimalInputResolution)>(state.fn_get_optimal), static_cast<xess_context_handle_t>(state.context), settings);
   const uint32_t init_flags = XeSSCommon::GetInitFlags(settings, exposure_texture, responsive_mask);
   const xess_d3d12_init_params_t init_params = {.outputResolution = output_res, .qualitySetting = quality, .initFlags = init_flags};
   const xess_result_t res =
      reinterpret_cast<decltype(&xessD3D12Init)>(state.fn_init_12)(static_cast<xess_context_handle_t>(state.context), &init_params);
   if (Failed(res))
   {
      state.refusal = {std::format("its init failed ({}), {}, flags 0x{:X}", int(res), FormatSizes(settings), init_flags), XeSSCommon::CanHeal(res)};
      return false;
   }
   state.velocity_scale.reset();
   state.exposure_multiplier.reset();
   state.exposure_texture = exposure_texture;
   state.responsive_mask = responsive_mask;
   state.context_initialized = true;
   state.settings = settings;
   return true;
}
} // namespace
#endif

bool UpdateSettings([[maybe_unused]] State& state, [[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] const SettingsData& settings)
{
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
   if (!command_list || !state.capabilities.supported)
      return false;
   if (state.context_initialized && state.settings == settings)
      return true;
   return InitContext(state, settings, state.exposure_texture && !settings.auto_exposure, state.responsive_mask);
#else
   return false;
#endif
}

bool Evaluate([[maybe_unused]] State& state, [[maybe_unused]] ID3D12GraphicsCommandList* command_list, [[maybe_unused]] const DrawInputs<ID3D12Resource>& inputs,
   [[maybe_unused]] const DrawParams& params)
{
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
   if (!state.capabilities.supported || !state.context_initialized || !command_list || !inputs.source_color || !inputs.output_color || !inputs.depth_buffer ||
      !inputs.motion_vectors)
      return false;
   // Init flags: the context is only initialized again when the game starts or stops giving its exposure or reactive mask
   const bool exposure_texture = inputs.exposure && !state.settings.auto_exposure;
   const bool responsive_mask = inputs.bias_mask != nullptr;
   if ((state.exposure_texture != exposure_texture || state.responsive_mask != responsive_mask) && !InitContext(state, state.settings, exposure_texture, responsive_mask))
      return false;
   if (state.velocity_scale != params.mvs_scale)
   {
      reinterpret_cast<decltype(&xessSetVelocityScale)>(state.fn_set_velocity_scale)(
         static_cast<xess_context_handle_t>(state.context), params.mvs_scale.x, params.mvs_scale.y);
      state.velocity_scale = params.mvs_scale;
   }
   // XeSS takes the texture instead of "exposureScale", so the pre-exposure goes through the multiplier it applies to either
   const float inverse_pre_exposure = params.pre_exposure == 0.f ? 1.f : (1.f / params.pre_exposure);
   const float exposure_multiplier = exposure_texture ? inverse_pre_exposure : 1.f;
   if (state.exposure_multiplier != exposure_multiplier)
   {
      reinterpret_cast<decltype(&xessSetExposureMultiplier)>(state.fn_set_exposure_multiplier)(
         static_cast<xess_context_handle_t>(state.context), exposure_multiplier);
      state.exposure_multiplier = exposure_multiplier;
   }
   Hooks::Lifetime::D3D12::Reference(command_list, state.context_lifetime);
   Hooks::Scope::Guard scope;
   xess_d3d12_execute_params_t exec = {
      .pColorTexture = inputs.source_color,
      .pVelocityTexture = inputs.motion_vectors,
      .pDepthTexture = inputs.depth_buffer,
      .pExposureScaleTexture = exposure_texture ? inputs.exposure : nullptr,
      .pResponsivePixelMaskTexture = inputs.bias_mask,
      .pOutputTexture = inputs.output_color,
      .jitterOffsetX = params.jitter_x,
      .jitterOffsetY = params.jitter_y,
      .exposureScale = exposure_texture ? 1.f : inverse_pre_exposure,
      .resetHistory = uint32_t(params.reset),
      .inputWidth = params.render_width ? params.render_width : state.settings.render_width,
      .inputHeight = params.render_height ? params.render_height : state.settings.render_height,
   };
   const xess_result_t res =
      reinterpret_cast<decltype(&xessD3D12Execute)>(state.fn_execute_12)(static_cast<xess_context_handle_t>(state.context), command_list, &exec);
   if (Failed(res))
   {
      state.refusal = {std::format("its execution failed ({})", int(res)), XeSSCommon::CanHeal(res)};
   }
   return !Failed(res);
#else
   return false;
#endif
}

int GetJitterPhases(const State& state)
{
   return XeSSCommon::ComputeJitterPhases(state.settings);
}
} // namespace XeSS
} // namespace D3D12
} // namespace SR
} // namespace Effects
} // namespace Luma
