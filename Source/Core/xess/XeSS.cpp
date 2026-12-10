#include "XeSS.h"

#if ENABLE_XESS

#if DX12
#include "xess/xess_d3d12.h"
#include <d3d12.h>
#else
#include "xess/xess_d3d11.h"
#endif

#include "../includes/debug.h"

#include <include/reshade.hpp>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <format>
#include <string>
#include <wrl/client.h>

#if DX12
namespace Intel::inline D3D12
#else
namespace Intel
#endif
{
#if DX12
   constexpr const char* xess_dll_name = "libxess.dll";
   using XeSSCreateContext = decltype(&xessD3D12CreateContext);
   using XeSSInit = decltype(&xessD3D12Init);
   using XeSSExecute = decltype(&xessD3D12Execute);
   using XeSSInitParams = xess_d3d12_init_params_t;
   using XeSSExecuteParams = xess_d3d12_execute_params_t;
#else
   constexpr const char* xess_dll_name = "libxess_dx11.dll";
   using XeSSCreateContext = decltype(&xessD3D11CreateContext);
   using XeSSInit = decltype(&xessD3D11Init);
   using XeSSExecute = decltype(&xessD3D11Execute);
   using XeSSInitParams = xess_d3d11_init_params_t;
   using XeSSExecuteParams = xess_d3d11_execute_params_t;
#endif

   struct XeSSInstanceData : public SR::InstanceData
   {
      HMODULE module = nullptr;
      XeSSCreateContext create_context = nullptr;
      XeSSInit init = nullptr;
      XeSSExecute execute = nullptr;
      decltype(&xessDestroyContext) destroy_context = nullptr;
      decltype(&xessGetOptimalInputResolution) get_optimal_input_resolution = nullptr;
      decltype(&xessSetVelocityScale) set_velocity_scale = nullptr;
      decltype(&xessSetLoggingCallback) set_logging_callback = nullptr;
      Microsoft::WRL::ComPtr<SR::Device> device;
      std::string version; // "version_name"

      xess_context_handle_t context = nullptr;
      // Reinitializing a context needs its command lists done, so a settings change creates a new one instead
      SR::DeferredReleases<xess_context_handle_t> retired_contexts;
   };

   bool Intel::XeSS::Init(SR::InstanceData*& data, SR::Device* device, IDXGIAdapter* adapter)
   {
      if (data)
      {
         Deinit(data); // This will also null the pointer
      }

#if !DX12
      // The D3D11 XeSS only runs on Intel GPUs, the others run the D3D12 one
      if (DXGI_ADAPTER_DESC adapter_desc = {}; !adapter || FAILED(adapter->GetDesc(&adapter_desc)) || adapter_desc.VendorId != SR::vendor_id_intel)
      {
         return false;
      }
#endif

      // From the game's folder, where the package puts it (not from the current directory)
      HMODULE module = LoadLibraryExA(xess_dll_name, nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!module)
      {
         reshade::log::message(reshade::log::level::warning, std::format("XeSS: {} not found next to the game's executable", xess_dll_name).c_str());
         return false;
      }

      auto& custom_data = reinterpret_cast<XeSSInstanceData*&>(data);
      custom_data = new XeSSInstanceData();
      custom_data->module = module;
      custom_data->device = device;
      custom_data->min_resolution = 32;
#if DX12
      custom_data->create_context = reinterpret_cast<XeSSCreateContext>(GetProcAddress(module, "xessD3D12CreateContext"));
      custom_data->init = reinterpret_cast<XeSSInit>(GetProcAddress(module, "xessD3D12Init"));
      custom_data->execute = reinterpret_cast<XeSSExecute>(GetProcAddress(module, "xessD3D12Execute"));
#else
      custom_data->create_context = reinterpret_cast<XeSSCreateContext>(GetProcAddress(module, "xessD3D11CreateContext"));
      custom_data->init = reinterpret_cast<XeSSInit>(GetProcAddress(module, "xessD3D11Init"));
      custom_data->execute = reinterpret_cast<XeSSExecute>(GetProcAddress(module, "xessD3D11Execute"));
#endif
      custom_data->destroy_context = reinterpret_cast<decltype(&xessDestroyContext)>(GetProcAddress(module, "xessDestroyContext"));
      custom_data->get_optimal_input_resolution = reinterpret_cast<decltype(&xessGetOptimalInputResolution)>(GetProcAddress(module, "xessGetOptimalInputResolution"));
      custom_data->set_velocity_scale = reinterpret_cast<decltype(&xessSetVelocityScale)>(GetProcAddress(module, "xessSetVelocityScale"));
      custom_data->set_logging_callback = reinterpret_cast<decltype(&xessSetLoggingCallback)>(GetProcAddress(module, "xessSetLoggingCallback"));
      const auto get_version = reinterpret_cast<decltype(&xessGetVersion)>(GetProcAddress(module, "xessGetVersion"));
      const auto is_optimal_driver = reinterpret_cast<decltype(&xessIsOptimalDriver)>(GetProcAddress(module, "xessIsOptimalDriver"));
      if (!custom_data->create_context || !custom_data->init || !custom_data->execute || !custom_data->destroy_context || !custom_data->get_optimal_input_resolution || !custom_data->set_velocity_scale || !custom_data->set_logging_callback || !get_version || !is_optimal_driver)
      {
         return false;
      }

      xess_version_t version = {};
      get_version(&version);
      custom_data->version = std::format("{}.{}.{}", version.major, version.minor, version.patch);
      custom_data->version_name = custom_data->version.c_str();

      // A context is the only support check (on D3D12 it fails without SM 6.4). It's destroyed right away: the ones that run are created by "UpdateSettings()"
      xess_context_handle_t probe_context = nullptr;
      const xess_result_t result = custom_data->create_context(device, &probe_context);
      if (result != XESS_RESULT_SUCCESS)
      {
         reshade::log::message(reshade::log::level::warning, std::format("XeSS {} ({}): not supported on this device ({})", custom_data->version, xess_dll_name, int(result)).c_str());
         return false;
      }
      if (is_optimal_driver(probe_context) == XESS_RESULT_WARNING_OLD_DRIVER)
      {
         reshade::log::message(reshade::log::level::warning, std::format("XeSS {}: the GPU driver is older than XeSS recommends", custom_data->version).c_str());
      }
      custom_data->destroy_context(probe_context);
      reshade::log::message(reshade::log::level::info, std::format("XeSS {} ({}): supported", custom_data->version, xess_dll_name).c_str());

      custom_data->is_supported = true;
      return true;
   }

   void Intel::XeSS::Deinit(SR::InstanceData*& data, SR::Device* optional_device)
   {
      auto& custom_data = reinterpret_cast<XeSSInstanceData*&>(data);
      if (!custom_data)
      {
         return;
      }

      // The device is going away, nothing of it runs anymore
      custom_data->retired_contexts.Retire(&custom_data->context);
      custom_data->retired_contexts.ReleaseAll([&](xess_context_handle_t* retired)
         { custom_data->destroy_context(*retired); });
      HMODULE module = custom_data->module;
      delete custom_data;
      custom_data = nullptr;
      FreeLibrary(module);
   }

   // The context (XeSS's own textures). The next "UpdateSettings()" creates it again.
   void Intel::XeSS::ReleaseResources(SR::InstanceData* data)
   {
      if (data)
      {
         auto* const custom_data = static_cast<XeSSInstanceData*>(data);
         custom_data->retired_contexts.Retire(&custom_data->context);
      }
   }

   void Intel::XeSS::ReleaseRetired(SR::InstanceData* data)
   {
      auto* const custom_data = static_cast<XeSSInstanceData*>(data);
      custom_data->retired_contexts.Release([&](xess_context_handle_t* retired)
         { custom_data->destroy_context(*retired); });
   }

   bool Intel::XeSS::UpdateSettings(SR::InstanceData* data, SR::CommandList* command_list, const SR::SettingsData& settings_data)
   {
      auto* custom_data = static_cast<XeSSInstanceData*>(data);
      if (!command_list || !custom_data || !custom_data->is_supported)
         return false;

      if (settings_data == custom_data->settings_data && custom_data->context)
      {
         return true;
      }

      custom_data->retired_contexts.Retire(&custom_data->context);

      if (const xess_result_t result = custom_data->create_context(custom_data->device.Get(), &custom_data->context); result != XESS_RESULT_SUCCESS)
      {
         // No retry policy here: without a context "Draw()" fails, and the games then suppress SR until an upscaler is picked again
         custom_data->context = nullptr;
         reshade::log::message(reshade::log::level::error, std::format("XeSS ({}): couldn't create the context ({})", xess_dll_name, int(result)).c_str());
         ASSERT_ONCE_MSG(false, "Couldn't create the XeSS context");
         return false;
      }
#if DEVELOPMENT
      custom_data->set_logging_callback(custom_data->context, XESS_LOGGING_LEVEL_WARNING, [](const char* message, xess_logging_level_t level)
         { reshade::log::message(level == XESS_LOGGING_LEVEL_ERROR ? reshade::log::level::error : reshade::log::level::warning, (std::string("XeSS: ") + message).c_str()); });
#endif

      const xess_2d_t output_resolution = {.x = settings_data.output_width, .y = settings_data.output_height};
      // The preset sets the model's upscaling range: native AA when nothing is upscaled, the widest range (1x-3x) for dynamic resolution, otherwise the preset
      // whose optimal render size is the closest to ours
      xess_quality_settings_t quality = XESS_QUALITY_SETTING_AA;
      if (settings_data.dynamic_resolution)
      {
         quality = XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
      }
      else if (settings_data.render_width < settings_data.output_width || settings_data.render_height < settings_data.output_height)
      {
         unsigned int best_delta = UINT_MAX;
         for (int i = XESS_QUALITY_SETTING_ULTRA_PERFORMANCE; i < XESS_QUALITY_SETTING_AA; i++)
         {
            xess_2d_t optimal = {}, min = {}, max = {};
            if (custom_data->get_optimal_input_resolution(custom_data->context, &output_resolution, xess_quality_settings_t(i), &optimal, &min, &max) != XESS_RESULT_SUCCESS)
               continue;
            const unsigned int delta = unsigned(std::abs(int(optimal.x) - int(settings_data.render_width)) + std::abs(int(optimal.y) - int(settings_data.render_height)));
            if (delta < best_delta)
            {
               best_delta = delta;
               quality = xess_quality_settings_t(i);
            }
         }
      }

      const XeSSInitParams init_params = {
         .outputResolution = output_resolution,
         .qualitySetting = quality,
         .initFlags = uint32_t((settings_data.inverted_depth ? XESS_INIT_FLAG_INVERTED_DEPTH : 0) | (settings_data.mvs_jittered ? XESS_INIT_FLAG_JITTERED_MV : 0) | (settings_data.auto_exposure ? XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE : 0) | (settings_data.hdr ? 0 : XESS_INIT_FLAG_LDR_INPUT_COLOR) |
                               ((!settings_data.auto_exposure && settings_data.exposure_texture) ? XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE : 0) | (settings_data.reactive_mask ? XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK : 0)),
      };
      // Compiles its pipelines synchronously (a few hundred ms, once per context)
      if (const xess_result_t result = custom_data->init(custom_data->context, &init_params); result != XESS_RESULT_SUCCESS)
      {
         custom_data->retired_contexts.Retire(&custom_data->context);
         reshade::log::message(reshade::log::level::error, std::format("XeSS ({}): couldn't initialize the context ({})", xess_dll_name, int(result)).c_str());
         ASSERT_ONCE_MSG(false, "Couldn't initialize the XeSS context");
         return false;
      }
      // Both in pixels from the current position to the previous one, as Luma's convention
      custom_data->set_velocity_scale(custom_data->context, settings_data.mvs_x_scale, settings_data.mvs_y_scale);

      custom_data->settings_data = settings_data;
      return true;
   }

   // The minimum the XeSS guide asks for (the same formula as FSR's)
   int Intel::XeSS::GetJitterPhases(const SR::InstanceData* data) const
   {
      return SR::GetFsrJitterPhases(data->settings_data.render_width, data->settings_data.output_width);
   }

   float Intel::XeSS::GetMipLODBias(const SR::InstanceData* data) const
   {
      return SR::GetXeSSMipLODBias(data->settings_data.render_height, data->settings_data.output_height);
   }

   bool Intel::XeSS::Draw(const SR::InstanceData* data, SR::CommandList* command_list, const DrawData& draw_data)
   {
      const auto* custom_data = static_cast<const XeSSInstanceData*>(data);
      // No context: "UpdateSettings()" failed or wasn't called since "ReleaseResources()"
      if (!custom_data->context)
      {
         return false;
      }

      // On D3D12, XeSS reads the inputs in "D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE" and writes the output in "D3D12_RESOURCE_STATE_UNORDERED_ACCESS",
      // without barriers of its own (see "DrawData")
      const SR::SettingsData& settings_data = custom_data->settings_data;
      const XeSSExecuteParams execute_params = {
         .pColorTexture = draw_data.source_color,
         .pVelocityTexture = draw_data.motion_vectors,
         .pDepthTexture = draw_data.depth_buffer,
         // Multiplies the input color (1x1, R32_FLOAT), like DLSS/FSR's exposure. Only read with the flag set at the context creation.
         .pExposureScaleTexture = ((!settings_data.auto_exposure && settings_data.exposure_texture) ? draw_data.exposure : nullptr),
         // R8_UNORM, 0-1 (clipped by XeSS's max responsive mask value). Only read with the flag set at the context creation.
         .pResponsivePixelMaskTexture = (settings_data.reactive_mask ? draw_data.bias_mask : nullptr),
         .pOutputTexture = draw_data.output_color,
         .jitterOffsetX = draw_data.jitter_x,
         .jitterOffsetY = draw_data.jitter_y,
         // Applied to the input and undone on the output: a pre-exposed input gets its exposure back
         .exposureScale = (draw_data.pre_exposure == 0.f ? 1.f : (1.f / draw_data.pre_exposure)),
         .resetHistory = uint32_t(draw_data.reset ? 1 : 0),
         // 0: the settings' render size (like DLSS)
         .inputWidth = (draw_data.render_width ? draw_data.render_width : settings_data.render_width),
         .inputHeight = (draw_data.render_height ? draw_data.render_height : settings_data.render_height),
      };

#if DX12
      const xess_result_t result = custom_data->execute(custom_data->context, command_list, &execute_params);
#else
      // XeSS records into its device's immediate context: on a deferred one it would run out of order
      if (command_list->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      {
         ASSERT_ONCE_MSG(false, "XeSS D3D11 needs to run on the immediate context");
         return false;
      }
      const xess_result_t result = custom_data->execute(custom_data->context, &execute_params);
#endif
      if (result != XESS_RESULT_SUCCESS)
      {
         reshade::log::message(reshade::log::level::error, std::format("XeSS ({}): execution failed ({})", xess_dll_name, int(result)).c_str());
         ASSERT_ONCE_MSG(false, "XeSS execution failed");
         return false;
      }
      return true;
   }
} // namespace Intel

#endif
