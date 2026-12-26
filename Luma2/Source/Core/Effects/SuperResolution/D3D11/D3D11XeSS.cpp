#include "Effects/SuperResolution/D3D11/D3D11XeSS.hpp"

#include <array>
#include <filesystem>
#include <format>
#include <span>
#include <utility>

#include <dxgi.h>
#include <wrl/client.h>

#include "Display/D3D11/D3D12Interop.hpp"
#include "Effects/SuperResolution/D3D11/D3D11InteropRefusal.hpp"
#include "Effects/SuperResolution/XeSSCommon.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"
#include "Utils/Strings.hpp"

#if defined(LUMA_USE_XESS) && LUMA_USE_XESS && defined(LUMA_USE_D3D12_INTEROP) && LUMA_USE_D3D12_INTEROP
#include <xess/xess_d3d11.h>
#include <xess/xess_d3d12.h>
#endif

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace SR {
namespace D3D11 {
namespace XeSS {
namespace D3D12Interop = Display::D3D11::D3D12Interop;
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS && defined(LUMA_USE_D3D12_INTEROP) && LUMA_USE_D3D12_INTEROP
namespace {
using XeSSCommon::Failed;
constexpr UINT VENDOR_ID_INTEL = 0x8086;
constexpr const wchar_t* XESS_DLL = L"libxess.dll";
constexpr const wchar_t* XESS_DX11_DLL = L"libxess_dx11.dll";

bool CreateContext(State& state, ID3D11Device* device)
{
   Hooks::Scope::Guard scope;
   auto* const context = reinterpret_cast<xess_context_handle_t*>(&state.context);
   const xess_result_t res = state.native_dx11 ? reinterpret_cast<decltype(&xessD3D11CreateContext)>(state.fn_create_context)(device, context)
                                               : reinterpret_cast<decltype(&xessD3D12CreateContext)>(state.fn_create_context)(state.interop->device_12.Get(), context);
   if (Failed(res) || !state.context)
   {
      state.context = nullptr;
      state.refusal = {std::format("it made no context ({})", int(res)), XeSSCommon::CanHeal(res)};
   }
   return state.context != nullptr;
}

void DestroyContext(State& state)
{
   Hooks::Scope::Guard scope;
   reinterpret_cast<decltype(&xessDestroyContext)>(state.fn_destroy_context)(static_cast<xess_context_handle_t>(state.context));
   state.context = nullptr;
   state.context_initialized = false;
}

bool InitInstance(State& state, ID3D11Device* device, D3D12Interop::Context* interop)
{
   state.fn_destroy_context = reinterpret_cast<void*>(GetProcAddress(state.module, "xessDestroyContext"));
   state.fn_get_optimal = reinterpret_cast<void*>(GetProcAddress(state.module, "xessGetOptimalInputResolution"));
   state.fn_set_velocity_scale = reinterpret_cast<void*>(GetProcAddress(state.module, "xessSetVelocityScale"));
   state.fn_set_exposure_multiplier = reinterpret_cast<void*>(GetProcAddress(state.module, "xessSetExposureMultiplier"));
   const auto get_version = reinterpret_cast<decltype(&xessGetVersion)>(GetProcAddress(state.module, "xessGetVersion"));
   if (!state.fn_destroy_context || !state.fn_get_optimal || !state.fn_set_velocity_scale || !state.fn_set_exposure_multiplier || !get_version)
      return false;

   xess_version_t ver = {};
   get_version(&ver);
   if (state.native_dx11)
   {
      state.fn_create_context = reinterpret_cast<void*>(GetProcAddress(state.module, "xessD3D11CreateContext"));
      state.fn_init_11 = reinterpret_cast<void*>(GetProcAddress(state.module, "xessD3D11Init"));
      state.fn_execute_11 = reinterpret_cast<void*>(GetProcAddress(state.module, "xessD3D11Execute"));
      if (!state.fn_create_context || !state.fn_init_11 || !state.fn_execute_11)
         return false;
   }
   else
   {
      state.fn_create_context = reinterpret_cast<void*>(GetProcAddress(state.module, "xessD3D12CreateContext"));
      state.fn_init_12 = reinterpret_cast<void*>(GetProcAddress(state.module, "xessD3D12Init"));
      state.fn_execute_12 = reinterpret_cast<void*>(GetProcAddress(state.module, "xessD3D12Execute"));
      if (!state.fn_create_context || !state.fn_init_12 || !state.fn_execute_12 || !interop || !D3D12Interop::Init(*interop, device))
         return false;
      state.interop = interop;
   }
   if (!CreateContext(state, device))
   {
      if (state.refusal)
      {
         Log::Error("SR: D3D11 XeSS isn't available, {}", state.refusal->reason);
      }
      return false;
   }
   state.capabilities.provider_version = std::format("{}.{}.{} ({})", ver.major, ver.minor, ver.patch, state.native_dx11 ? "DX11" : "DX12 interop");
   Log::Info("SR: D3D11 XeSS {} initialized", state.capabilities.provider_version);
   return true;
}
} // namespace
#endif

bool Init([[maybe_unused]] State& state, [[maybe_unused]] ID3D11Device* device, [[maybe_unused]] D3D12Interop::Context* interop)
{
   Deinit(state);
   state.capabilities.initialized = true;
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS && defined(LUMA_USE_D3D12_INTEROP) && LUMA_USE_D3D12_INTEROP
   if (!device)
      return false;
   ComPtr<IDXGIDevice> dxgi_device;
   ComPtr<IDXGIAdapter> adapter;
   DXGI_ADAPTER_DESC adapter_desc = {};
   const bool is_intel = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) && SUCCEEDED(dxgi_device->GetAdapter(&adapter)) &&
      SUCCEEDED(adapter->GetDesc(&adapter_desc)) && adapter_desc.VendorId == VENDOR_ID_INTEL;

   const auto folder = System::Paths::GetRuntimeDirectory(L"XeSS", XESS_DLL);
   const auto try_load = [&](const wchar_t* dll_name, bool native_dx11) {
      HMODULE mod = LoadLibraryExW((folder / dll_name).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
      if (!mod)
      {
         Log::Info("SR: {} not found next to Luma, D3D11 XeSS can't use it", Utils::Strings::ToUtf8(dll_name));
         return false;
      }
      Hooks::Scope::AddIgnoredModule(mod);
      state.module = mod;
      state.native_dx11 = native_dx11;
      state.capabilities.auto_selectable = is_intel;
      state.capabilities.min_resolution = 32;
      if (InitInstance(state, device, interop))
      {
         state.capabilities.supported = true;
         return true;
      }
      Log::Info("SR: D3D11 XeSS didn't start with {}", Utils::Strings::ToUtf8(dll_name));
      Deinit(state);
      state.capabilities.initialized = true;
      return false;
   };
   if (is_intel && try_load(XESS_DX11_DLL, true))
      return true;
   const bool loaded = try_load(XESS_DLL, false);
   state.capabilities.requires_dx12_interop = loaded || !is_intel;
   return loaded;
#else
   return false;
#endif
}

void ReleaseResources([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS && defined(LUMA_USE_D3D12_INTEROP) && LUMA_USE_D3D12_INTEROP
   if (state.context && (state.native_dx11 || (state.interop && D3D12Interop::HasPassed(*state.interop, state.last_use))))
      DestroyContext(state);
#endif
}

void Deinit([[maybe_unused]] State& state)
{
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS && defined(LUMA_USE_D3D12_INTEROP) && LUMA_USE_D3D12_INTEROP
   if (state.context && (state.native_dx11 || !state.interop || D3D12Interop::WaitForIdle(*state.interop)))
      DestroyContext(state);
   state.context = nullptr;
   if (state.module)
   {
      Hooks::Scope::RemoveIgnoredModule(state.module);
      FreeLibrary(state.module);
      state.module = nullptr;
   }
#endif
   state.context_initialized = false;
   state.exposure_texture = false;
   state.responsive_mask = false;
   state.interop = nullptr;
   state.capabilities = {};
   state.settings = {};
}

#if defined(LUMA_USE_XESS) && LUMA_USE_XESS && defined(LUMA_USE_D3D12_INTEROP) && LUMA_USE_D3D12_INTEROP
namespace {
bool InitContext(State& state, const SettingsData& settings, bool exposure_texture, bool responsive_mask)
{
   Hooks::Scope::Guard scope;
   if (!state.native_dx11 && state.interop && !D3D12Interop::WaitForIdle(*state.interop))
   {
      state.refusal = GetInteropRefusal(*state.interop);
      return false;
   }
   state.context_initialized = false;

   const xess_2d_t output_res = {.x = settings.output_width, .y = settings.output_height};
   const xess_quality_settings_t quality =
      XeSSCommon::SelectQuality(reinterpret_cast<decltype(&xessGetOptimalInputResolution)>(state.fn_get_optimal), static_cast<xess_context_handle_t>(state.context), settings);
   const uint32_t init_flags = XeSSCommon::GetInitFlags(settings, exposure_texture, responsive_mask);
   xess_result_t res = XESS_RESULT_ERROR_UNKNOWN;
   if (state.native_dx11)
   {
      const xess_d3d11_init_params_t params = {.outputResolution = output_res, .qualitySetting = quality, .initFlags = init_flags};
      res = reinterpret_cast<decltype(&xessD3D11Init)>(state.fn_init_11)(static_cast<xess_context_handle_t>(state.context), &params);
   }
   else
   {
      const xess_d3d12_init_params_t params = {.outputResolution = output_res, .qualitySetting = quality, .initFlags = init_flags};
      res = reinterpret_cast<decltype(&xessD3D12Init)>(state.fn_init_12)(static_cast<xess_context_handle_t>(state.context), &params);
   }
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

bool UpdateSettings([[maybe_unused]] State& state, [[maybe_unused]] ID3D11DeviceContext* context, [[maybe_unused]] const SettingsData& settings)
{
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS && defined(LUMA_USE_D3D12_INTEROP) && LUMA_USE_D3D12_INTEROP
   if (!context || !state.capabilities.supported)
      return false;
   if (!state.context)
   {
      ComPtr<ID3D11Device> device;
      context->GetDevice(&device);
      if (!CreateContext(state, device.Get()))
         return false;
   }
   if (state.context_initialized && state.settings == settings)
      return true;
   return InitContext(state, settings, state.exposure_texture && !settings.auto_exposure, state.responsive_mask);
#else
   return false;
#endif
}

bool Evaluate([[maybe_unused]] State& state, [[maybe_unused]] ID3D11DeviceContext* context, [[maybe_unused]] const DrawInputs<ID3D11Resource>& inputs,
   [[maybe_unused]] const DrawParams& params)
{
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS && defined(LUMA_USE_D3D12_INTEROP) && LUMA_USE_D3D12_INTEROP
   using Slot = D3D12Interop::TextureSlot;
   if (!state.capabilities.supported || !state.context_initialized || !inputs.source_color || !inputs.output_color || !inputs.depth_buffer ||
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

   const auto fill_common = [&](auto& exec) {
      exec.jitterOffsetX = params.jitter_x;
      exec.jitterOffsetY = params.jitter_y;
      exec.exposureScale = exposure_texture ? 1.f : inverse_pre_exposure;
      exec.resetHistory = uint32_t(params.reset);
      exec.inputWidth = params.render_width ? params.render_width : state.settings.render_width;
      exec.inputHeight = params.render_height ? params.render_height : state.settings.render_height;
   };

   Hooks::Scope::Guard scope;
   if (state.native_dx11)
   {
      if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      {
         state.refusal = {"the game draws on a deferred context"};
         return false;
      }
      xess_d3d11_execute_params_t exec = {
         .pColorTexture = inputs.source_color,
         .pVelocityTexture = inputs.motion_vectors,
         .pDepthTexture = inputs.depth_buffer,
         .pExposureScaleTexture = exposure_texture ? inputs.exposure : nullptr,
         .pResponsivePixelMaskTexture = inputs.bias_mask,
         .pOutputTexture = inputs.output_color,
      };
      fill_common(exec);
      const xess_result_t res = reinterpret_cast<decltype(&xessD3D11Execute)>(state.fn_execute_11)(static_cast<xess_context_handle_t>(state.context), &exec);
      if (Failed(res))
      {
         state.refusal = {std::format("its execution failed ({})", int(res)), XeSSCommon::CanHeal(res)};
      }
      return !Failed(res);
   }

   if (!state.interop)
      return false;
   std::array<std::pair<Slot, ID3D11Resource*>, 6> all_slots = {{
      {Slot::Color, inputs.source_color},
      {Slot::Depth, inputs.depth_buffer},
      {Slot::MotionVectors, inputs.motion_vectors},
      {Slot::Output, inputs.output_color},
   }};
   size_t slot_count = 4;
   if (exposure_texture)
      all_slots[slot_count++] = {Slot::Exposure, inputs.exposure};
   if (responsive_mask)
      all_slots[slot_count++] = {Slot::Reactive, inputs.bias_mask};
   const std::span slots(all_slots.data(), slot_count);
   for (const auto& [slot, res] : slots)
   {
      const bool ready = slot == Slot::Output
         ? D3D12Interop::UpdateSharedTextureFrom(*state.interop, state.interop->textures[size_t(slot)], res, false, true)
         : D3D12Interop::CopyInput(*state.interop, slot, context, res);
      if (!ready)
      {
         state.refusal = GetInteropRefusal(*state.interop);
         return false;
      }
   }

   ID3D12GraphicsCommandList* const list_12 = D3D12Interop::BeginCommandList(*state.interop, context);
   if (!list_12)
   {
      state.refusal = GetInteropRefusal(*state.interop);
      return false;
   }

   D3D12_RESOURCE_BARRIER barriers[all_slots.size()] = {};
   for (size_t i = 0; i < slots.size(); i++)
   {
      const Slot slot = slots[i].first;
      barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barriers[i].Transition = {state.interop->textures[size_t(slot)].resource_12.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
         slot == Slot::Output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
   }
   list_12->ResourceBarrier(UINT(slots.size()), barriers);

   xess_d3d12_execute_params_t exec = {
      .pColorTexture = state.interop->textures[size_t(Slot::Color)].resource_12.Get(),
      .pVelocityTexture = state.interop->textures[size_t(Slot::MotionVectors)].resource_12.Get(),
      .pDepthTexture = state.interop->textures[size_t(Slot::Depth)].resource_12.Get(),
      .pExposureScaleTexture = exposure_texture ? state.interop->textures[size_t(Slot::Exposure)].resource_12.Get() : nullptr,
      .pResponsivePixelMaskTexture = responsive_mask ? state.interop->textures[size_t(Slot::Reactive)].resource_12.Get() : nullptr,
      .pOutputTexture = state.interop->textures[size_t(Slot::Output)].resource_12.Get(),
   };
   fill_common(exec);
   const xess_result_t res =
      reinterpret_cast<decltype(&xessD3D12Execute)>(state.fn_execute_12)(static_cast<xess_context_handle_t>(state.context), list_12, &exec);
   if (Failed(res))
   {
      state.refusal = {std::format("its execution failed ({})", int(res)), XeSSCommon::CanHeal(res)};
   }

   for (auto& b : barriers)
      std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
   list_12->ResourceBarrier(UINT(slots.size()), barriers);

   if (!D3D12Interop::ExecuteCommandList(*state.interop, context))
   {
      state.refusal = GetInteropRefusal(*state.interop);
      return false;
   }
   state.last_use = state.interop->fence_value;
   if (Failed(res))
      return false;
   context->CopyResource(inputs.output_color, state.interop->textures[size_t(Slot::Output)].resource_11.Get());
   return true;
#else
   return false;
#endif
}

int GetJitterPhases(const State& state)
{
   return XeSSCommon::ComputeJitterPhases(state.settings);
}
} // namespace XeSS
} // namespace D3D11
} // namespace SR
} // namespace Effects
} // namespace Luma
