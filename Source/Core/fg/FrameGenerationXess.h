#pragma once

// XeSS frame generation (XeFG) with its mandatory latency library (XeLL), on any GPU with Shader Model 6.4: the dll's swapchain proxy generates in its
// "Present()", and off Intel's GPUs its own thread paces the presents.
#include "FrameGeneration.h"

#include "xell/xell_d3d12.h"
#include "xess_fg/xefg_swapchain_d3d12.h"
#if DEVELOPMENT
#include "xess_fg/xefg_swapchain_debug.h"
#endif

#include <algorithm>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>

namespace FrameGeneration
{
   class XessGenerator : public Generator
   {
   public:
      // Null if this PC may run it, else why not (a literal, for the UI)
      static const char* GetUnavailableReason(const std::filesystem::path& directory)
      {
         return HasFiles(directory, {L"libxess_fg.dll", L"libxell.dll"}) ? nullptr : FILES_FAILURE;
      }

      XessGenerator()
      {
         limits.listed_multiplier = MAX_XESS_MULTIPLIER;
      }
      ~XessGenerator() override
      {
         DestroySwapchain();
         // With the proxy still referenced its code has to stay
         if (swapchain || fg)
         {
            return;
         }
         for (const HMODULE module : {fg_module, xell_module})
         {
            if (module)
            {
               FreeLibrary(module);
            }
         }
      }

      Microsoft::WRL::ComPtr<IDXGISwapChain4> CreateSwapchain(IDXGIFactory2* factory, ID3D12CommandQueue* game_queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc) override
      {
         if (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
         {
            return Fail(SCRGB_FAILURE);
         }
         if (!LoadApi())
         {
            return nullptr;
         }
         Microsoft::WRL::ComPtr<ID3D12Device> device;
         if (FAILED(game_queue->GetDevice(IID_PPV_ARGS(&device))))
         {
            return Fail("The queue has no D3D12 device");
         }
         queue = game_queue;

         // XeFG only starts with XeLL made and enabled
         if (const xell_result_t result = xell_create(device.Get(), &xell); result != XELL_RESULT_SUCCESS)
         {
            xell = nullptr;
            return Fail("XeLL doesn't support this GPU or driver", result);
         }
#if DEVELOPMENT
         xell_set_logging(xell, XELL_LOGGING_LEVEL_WARNING, LatencyLogCallback);
#endif
         sleep_params = {.bLowLatencyMode = 1};
         if (const xell_result_t result = xell_set_sleep_mode(xell, &sleep_params); result != XELL_RESULT_SUCCESS)
         {
            return Fail("XeLL refused its low latency mode", result);
         }
         if (const xefg_swapchain_result_t result = fg_create(device.Get(), &fg); result < 0)
         {
            fg = nullptr;
            return Fail("XeSS frame generation doesn't support this GPU or driver", result);
         }
#if DEVELOPMENT
         constexpr xefg_swapchain_logging_level_t LOGGING_LEVEL = XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO;
#else
         constexpr xefg_swapchain_logging_level_t LOGGING_LEVEL = XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR;
#endif
         fg_set_logging(fg, LOGGING_LEVEL, LogCallback, nullptr);
         if (const xefg_swapchain_result_t result = fg_set_latency(fg, xell); result < 0)
         {
            return Fail("XeSS frame generation refused XeLL", result);
         }
         // The depth and motion vector flags are fixed here, before the game's are known: "Prepare()" refuses the others.
         // The UI composition stays off, as Intel recommends: the UI is interpolated too (with the HUD-less color's help), instead of only changing with the rendered frames.
         // The runtime's answer, not a list of GPUs (Intel's own ones can show more than 2 frames per rendered one)
         xefg_swapchain_properties_t properties = {};
         const bool has_properties = fg_get_properties(fg, &properties) >= 0;
         limits.max_multiplier = (has_properties ? (std::clamp)(properties.maxSupportedInterpolations + 1, 2u, MAX_XESS_MULTIPLIER) : 2);
         Log(reshade::log::level::info, "XeSS can show up to %u frames per rendered one here", limits.max_multiplier);
         const xefg_swapchain_d3d12_init_params_t init_params = {
            .initFlags = XEFG_SWAPCHAIN_INIT_FLAG_NONE,
            .maxInterpolatedFrames = limits.max_multiplier - 1,
            .uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO,
         };
         if (const xefg_swapchain_result_t result = fg_init(fg, window, &desc, fullscreen_desc, game_queue, factory, &init_params); result < 0)
         {
            return Fail("XeSS refused to create the swapchain", result);
         }
         if (const xefg_swapchain_result_t result = fg_get_swapchain(fg, IID_PPV_ARGS(&swapchain)); result < 0)
         {
            return Fail("XeSS gave no swapchain", result);
         }
         multiplier = limits.max_multiplier; // What it starts with
         swapchain->AddRef();
         idle_references = swapchain->Release();
         return swapchain;
      }

      bool Prepare(ID3D12GraphicsCommandList* list, const PrepareDesc& desc) override
      {
         if (!swapchain)
         {
            return false;
         }
         if (desc.inverted_depth || desc.mvs_jittered)
         {
            prepare_failure = "XeSS frame generation doesn't support this game yet";
            return false;
         }
         const auto present_id = uint32_t(desc.frame_id);
         xefg_swapchain_frame_constant_data_t constants = {
            .jitterOffsetX = desc.jitter_x,
            .jitterOffsetY = desc.jitter_y,
            .motionVectorScaleX = desc.mvs_x_scale,
            .motionVectorScaleY = desc.mvs_y_scale,
            .resetHistory = uint32_t(NeedsReset(desc)),
            .frameRenderTime = desc.frame_ms,
         };
         memcpy(constants.viewMatrix, desc.view, sizeof(constants.viewMatrix));
         memcpy(constants.projectionMatrix, desc.projection, sizeof(constants.projectionMatrix));
         bool tagged = fg_tag_constants(fg, present_id, &constants) >= 0;
         const auto tag = [&](xefg_swapchain_resource_type_t type, ID3D12Resource* resource)
         {
            const xefg_swapchain_d3d12_resource_data_t data = {
               .type = type,
               .validity = XEFG_SWAPCHAIN_RV_ONLY_NOW, // Copied in the list
               .resourceSize = {desc.render_width, desc.render_height},
               .pResource = resource,
               .incomingState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            };
            tagged = tagged && fg_tag_resource(fg, list, present_id, &data) >= 0;
         };
         tag(XEFG_SWAPCHAIN_RES_DEPTH, desc.depth);
         tag(XEFG_SWAPCHAIN_RES_MOTION_VECTOR, desc.motion_vectors);
         if (!tagged)
         {
            prepare_failure = "XeSS refused the scene inputs";
            return false;
         }
         last_prepared_frame_id = desc.frame_id;
         return true;
      }

      const char* Configure(const PresentDesc& desc) override
      {
         if (!swapchain)
         {
            return "XeSS has no swapchain";
         }
         const auto present_id = uint32_t(desc.frame_id);
         // Of the last present
         xefg_swapchain_present_status_t status = {};
         if (fg_present_status(fg, &status) == XEFG_SWAPCHAIN_RESULT_SUCCESS && status.framesPresented > 0)
         {
            stats.real++;
            stats.generated += status.framesPresented - 1;
            // Single ones are normal, after a reset or when it turns on
            skipped_presents = (enabled && status.framesPresented == 1 ? skipped_presents + 1 : 0);
         }
#if DEVELOPMENT
         if (status.frameGenResult != last_result)
         {
            last_result = status.frameGenResult;
            Log(reshade::log::level::info, "XeSS's generation result is %d now", int(last_result));
         }
         if (desc.debug_flags != debug_flags)
         {
            debug_flags = desc.debug_flags;
            fg_enable_debug(fg, XEFG_SWAPCHAIN_DEBUG_FEATURE_TAG_INTERPOLATED_FRAMES, (debug_flags & 1) != 0, nullptr);
            fg_enable_debug(fg, XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION, (debug_flags & 2) != 0, nullptr);
            fg_enable_debug(fg, XEFG_SWAPCHAIN_DEBUG_FEATURE_PRESENT_FAILED_INTERPOLATION, (debug_flags & 4) != 0, nullptr);
            fg_set_ui_composition(fg, (debug_flags & 16) != 0 ? XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED : XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_DISABLED);
         }
#endif

         const char* reason = std::exchange(prepare_failure, nullptr);
         if (desc.generate && !reason)
         {
            DXGI_SWAP_CHAIN_DESC1 swapchain_desc = {};
            swapchain->GetDesc1(&swapchain_desc);
            BOOL fullscreen = FALSE;
            swapchain->GetFullscreenState(&fullscreen, nullptr);
            if (desc.encoding == ColorEncoding::SCRGB || swapchain_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
            {
               reason = SCRGB_FAILURE;
            }
            else if (fullscreen)
            {
               reason = "XeSS doesn't support exclusive fullscreen";
            }
            else if (desc.frame_id != last_prepared_frame_id)
            {
               reason = "XeSS got no scene inputs this frame";
            }
            else if (desc.hudless)
            {
               const xefg_swapchain_d3d12_resource_data_t data = {
                  .type = XEFG_SWAPCHAIN_RES_HUDLESS_COLOR,
                  .validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT,
                  .resourceSize = {swapchain_desc.Width, swapchain_desc.Height},
                  .pResource = desc.hudless,
                  .incomingState = D3D12_RESOURCE_STATE_COMMON,
               };
               if (fg_tag_resource(fg, nullptr, present_id, &data) < 0)
               {
                  reason = "XeSS refused the frame without the UI";
               }
            }
         }
         // Only on a change, as it can compile shaders. Not tried again after a failure.
         if (const uint32_t wanted_multiplier = limits.Clamp(desc.multiplier); wanted_multiplier != multiplier)
         {
            multiplier = wanted_multiplier;
            if (const xefg_swapchain_result_t result = fg_set_interpolated_frames(fg, multiplier - 1); result < 0)
            {
               Log(reshade::log::level::error, "XeSS refused the %ux multiplier (%d)", multiplier, int(result));
            }
         }
         // Only on a change: turning it off discards the history
         if (const bool enable = desc.generate && !reason; enable != enabled)
         {
            if (fg_set_enabled(fg, enable) >= 0)
            {
               enabled = enable;
            }
            else
            {
               reason = "XeSS refused to turn on";
            }
         }
         else if (enabled && status.frameGenResult < 0)
         {
            reason = "XeSS failed to generate the last frame";
         }
         else if (constexpr uint32_t MAX_SKIPPED_PRESENTS = 30; skipped_presents >= MAX_SKIPPED_PRESENTS)
         {
            reason = "XeSS skips the frames";
         }
         // XeLL counts the generated frames too
         if (const uint32_t frame_limit_us = (enabled ? desc.GetFrameLimitUs() : 0); frame_limit_us != sleep_params.minimumIntervalUs)
         {
            sleep_params.minimumIntervalUs = frame_limit_us;
            DrainQueue(queue.Get()); // Intel wants the GPU idle for it
            xell_set_sleep_mode(xell, &sleep_params);
         }
         fg_set_present_id(fg, present_id);

         // The first frame had no sleep, which has to come before its markers
         if (latency_frame_id == present_id)
         {
            xell_add_marker(xell, present_id, XELL_SIMULATION_END);
            xell_add_marker(xell, present_id, XELL_RENDERSUBMIT_END);
         }
         xell_add_marker(xell, present_id, XELL_PRESENT_START);
         latency_frame_id = present_id;
         return reason;
      }

      // XeLL has no boost
      void FinishPresent(bool) override
      {
         if (!swapchain)
         {
            return;
         }
         xell_add_marker(xell, latency_frame_id, XELL_PRESENT_END);
         latency_frame_id++;
         xell_sleep(xell, latency_frame_id);
         // An approximation: the simulation and the submission span the whole CPU frame, as in Luma's Reflex
         xell_add_marker(xell, latency_frame_id, XELL_SIMULATION_START);
         xell_add_marker(xell, latency_frame_id, XELL_RENDERSUBMIT_START);
      }

      void ReleaseFrameResources() override
      {
         if (!swapchain)
         {
            return;
         }
         if (enabled)
         {
            fg_set_enabled(fg, 0);
            enabled = false;
         }
         DrainQueue(queue.Get()); // The lists that copied the inputs reference the proxy's resources
      }

      // XeFG can only be destroyed once nothing else references its proxy, otherwise it crashes later. This runs right before the last release, so the rest
      // is then left to the destructor's call.
      void DestroySwapchain() override
      {
         ReleaseFrameResources();
         prepare_failure = nullptr;
         if (swapchain)
         {
            swapchain->AddRef();
            if (swapchain->Release() > idle_references)
            {
               return;
            }
            swapchain.Reset();
         }
         if (fg)
         {
            // As with the swapchain above. XeLL has to outlive it.
            if (const xefg_swapchain_result_t result = fg_destroy(fg); result < 0)
            {
               Log(reshade::log::level::error, "XeSS couldn't be destroyed (%d), something still uses its buffers", int(result));
               return;
            }
            fg = nullptr;
         }
         if (xell)
         {
            xell_destroy(xell);
            xell = nullptr;
         }
         queue.Reset();
      }

      bool OwnsLatency() const override
      {
         return true;
      }

   private:
      static constexpr uint32_t MAX_XESS_MULTIPLIER = 4;
      static constexpr const char* FILES_FAILURE = "libxess_fg.dll or libxell.dll is missing next to the game's executable";
      // XeSS takes no fp16, which we also present on SDR displays
      static constexpr const char* SCRGB_FAILURE = "XeSS frame generation needs HDR to be on in Windows";

      std::nullptr_t Fail(const char* reason, int result = 0)
      {
         failure = reason;
         Log(reshade::log::level::error, "%s (%d), so frame generation is off", reason, result);
         return nullptr;
      }

      bool LoadApi()
      {
         // From the game's folder. XeFG calls XeLL through its context.
         xell_module = LoadLibraryExW(L"libxell.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
         fg_module = LoadLibraryExW(L"libxess_fg.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
         bool loaded = xell_module && fg_module;
         const char* reason = FILES_FAILURE;
         if (loaded)
         {
            const auto import = [&loaded](HMODULE module, const char* name, auto* function)
            {
               *function = reinterpret_cast<std::remove_pointer_t<decltype(function)>>(GetProcAddress(module, name));
               loaded &= *function != nullptr;
            };
            import(xell_module, "xellD3D12CreateContext", &xell_create);
            import(xell_module, "xellDestroyContext", &xell_destroy);
            import(xell_module, "xellSetSleepMode", &xell_set_sleep_mode);
            import(xell_module, "xellSleep", &xell_sleep);
            import(xell_module, "xellAddMarkerData", &xell_add_marker);
#if DEVELOPMENT
            import(xell_module, "xellSetLoggingCallback", &xell_set_logging);
            import(fg_module, "xefgSwapChainEnableDebugFeature", &fg_enable_debug);
            import(fg_module, "xefgSwapChainSetUiCompositionState", &fg_set_ui_composition);
#endif
            import(fg_module, "xefgSwapChainGetVersion", &fg_get_version);
            import(fg_module, "xefgSwapChainGetProperties", &fg_get_properties);
            import(fg_module, "xefgSwapChainSetNumInterpolatedFrames", &fg_set_interpolated_frames);
            import(fg_module, "xefgSwapChainD3D12CreateContext", &fg_create);
            import(fg_module, "xefgSwapChainD3D12InitFromSwapChainDesc", &fg_init);
            import(fg_module, "xefgSwapChainD3D12GetSwapChainPtr", &fg_get_swapchain);
            import(fg_module, "xefgSwapChainD3D12TagFrameResource", &fg_tag_resource);
            import(fg_module, "xefgSwapChainTagFrameConstants", &fg_tag_constants);
            import(fg_module, "xefgSwapChainSetEnabled", &fg_set_enabled);
            import(fg_module, "xefgSwapChainSetPresentId", &fg_set_present_id);
            import(fg_module, "xefgSwapChainGetLastPresentStatus", &fg_present_status);
            import(fg_module, "xefgSwapChainSetLatencyReduction", &fg_set_latency);
            import(fg_module, "xefgSwapChainSetLoggingCallback", &fg_set_logging);
            import(fg_module, "xefgSwapChainDestroy", &fg_destroy);
            reason = "The XeSS files are of another version"; // They lack some of the entry points
         }
         if (!loaded)
         {
            Fail(reason);
            return false;
         }
         if (xefg_swapchain_version_t number = {}; fg_get_version(&number) >= 0)
         {
            version = std::to_string(number.major) + "." + std::to_string(number.minor) + "." + std::to_string(number.patch);
         }
         return true;
      }

      // From any thread
      static void LogCallback(const char* message, xefg_swapchain_logging_level_t level, void*)
      {
         reshade::log::level log_level = reshade::log::level::info;
         if (level >= XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING)
         {
            log_level = (level == XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR ? reshade::log::level::error : reshade::log::level::warning);
         }
         Log(log_level, "XeFG: %s", message ? message : "");
      }

#if DEVELOPMENT
      static void LatencyLogCallback(const char* message, xell_logging_level_t level)
      {
         Log(level == XELL_LOGGING_LEVEL_ERROR ? reshade::log::level::error : reshade::log::level::warning, "XeLL: %s", message ? message : "");
      }
#endif

      HMODULE xell_module = nullptr, fg_module = nullptr;
      decltype(&xellD3D12CreateContext) xell_create = nullptr;
      decltype(&xellDestroyContext) xell_destroy = nullptr;
      decltype(&xellSetSleepMode) xell_set_sleep_mode = nullptr;
      decltype(&xellSleep) xell_sleep = nullptr;
      decltype(&xellAddMarkerData) xell_add_marker = nullptr;
      decltype(&xefgSwapChainGetVersion) fg_get_version = nullptr;
      decltype(&xefgSwapChainGetProperties) fg_get_properties = nullptr;
      decltype(&xefgSwapChainSetNumInterpolatedFrames) fg_set_interpolated_frames = nullptr;
      decltype(&xefgSwapChainD3D12CreateContext) fg_create = nullptr;
      decltype(&xefgSwapChainD3D12InitFromSwapChainDesc) fg_init = nullptr;
      decltype(&xefgSwapChainD3D12GetSwapChainPtr) fg_get_swapchain = nullptr;
      decltype(&xefgSwapChainD3D12TagFrameResource) fg_tag_resource = nullptr;
      decltype(&xefgSwapChainTagFrameConstants) fg_tag_constants = nullptr;
      decltype(&xefgSwapChainSetEnabled) fg_set_enabled = nullptr;
      decltype(&xefgSwapChainSetPresentId) fg_set_present_id = nullptr;
      decltype(&xefgSwapChainGetLastPresentStatus) fg_present_status = nullptr;
      decltype(&xefgSwapChainSetLatencyReduction) fg_set_latency = nullptr;
      decltype(&xefgSwapChainSetLoggingCallback) fg_set_logging = nullptr;
      decltype(&xefgSwapChainDestroy) fg_destroy = nullptr;
#if DEVELOPMENT
      decltype(&xellSetLoggingCallback) xell_set_logging = nullptr;
      decltype(&xefgSwapChainEnableDebugFeature) fg_enable_debug = nullptr;
      decltype(&xefgSwapChainSetUiCompositionState) fg_set_ui_composition = nullptr;
      uint32_t debug_flags = 0; // As applied
      int last_result = 0;
#endif

      Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
      xell_context_handle_t xell = nullptr;
      xell_sleep_params_t sleep_params = {}; // As applied
      xefg_swapchain_handle_t fg = nullptr;
      Microsoft::WRL::ComPtr<IDXGISwapChain4> swapchain; // Keeps the proxy until XeFG can go, ReShade warns about this reference
      ULONG idle_references = 0;                         // The proxy's before anything else got it: ours and XeFG's own

      const char* prepare_failure = nullptr; // Of the frame that isn't presented yet
      bool enabled = false;
      uint32_t multiplier = 2;       // As applied
      uint32_t skipped_presents = 0; // In a row, without a generated frame although enabled
      uint32_t latency_frame_id = 0; // XeLL's current frame. Only the presenting thread uses it.
   };
} // namespace FrameGeneration
