#pragma once

// DLSS frame generation (DLSS-G) through Streamline with manual hooking: the device, the queue and the super resolution's NGX stay native, only the
// swapchain comes from Streamline, which owns the presents and their pacing. Its dlls are loaded from "<exe>\Streamline", nothing is linked.
#include "FrameGeneration.h"

#include "../../External/Streamline/include/sl.h"
#include "../../External/Streamline/include/sl_dlss_g.h"
#include "../../External/Streamline/include/sl_matrix_helpers.h"
#include "../../External/Streamline/include/sl_pcl.h"
#include "../../External/Streamline/include/sl_reflex.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>
#include <string>
#include <type_traits>

namespace FrameGeneration
{
   class DlssGenerator : public Generator
   {
   public:
      // Null if this PC may run it, else why not (a literal, for the UI). "vendor_id": the GPU's, 0 if unknown.
      static const char* GetUnavailableReason(const std::filesystem::path& directory, uint32_t vendor_id)
      {
         if (vendor_id != 0 && vendor_id != NVIDIA_VENDOR_ID)
         {
            return "Needs an NVIDIA GPU";
         }
         if (!HasFiles(directory, {L"Streamline/sl.interposer.dll", L"Streamline/sl.common.dll", L"Streamline/sl.dlss_g.dll", L"Streamline/sl.reflex.dll", L"Streamline/sl.pcl.dll", L"Streamline/nvngx_dlssg.dll"}))
         {
            return "Its dlls are missing in the \"Streamline\" folder next to the game's executable";
         }
         return nullptr;
      }

      DlssGenerator()
      {
         limits.listed_multiplier = MAX_MULTIPLIER;
         limits.lists_dynamic = true;
      }
      ~DlssGenerator() override
      {
         DestroySwapchain();
      }

      Microsoft::WRL::ComPtr<IDXGISwapChain4> CreateSwapchain(IDXGIFactory2* factory, ID3D12CommandQueue* game_queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc) override
      {
         if (!StartStreamline(game_queue))
         {
            return nullptr;
         }
         // Streamline puts its own proxy in place of the pointer, with its own reference: the caller's one stays the caller's
         IDXGIFactory2* upgraded = factory;
         if (const sl::Result result = upgrade_interface(reinterpret_cast<void**>(&upgraded)); result != sl::Result::eOk || upgraded == factory)
         {
            Fail("Streamline refused the DXGI factory", result);
            return nullptr;
         }
         Microsoft::WRL::ComPtr<IDXGIFactory2> factory_proxy;
         factory_proxy.Attach(upgraded);
         Microsoft::WRL::ComPtr<IDXGISwapChain1> swapchain1;
         Microsoft::WRL::ComPtr<IDXGISwapChain4> created;
         if (const HRESULT result = factory_proxy->CreateSwapChainForHwnd(game_queue, window, &desc, fullscreen_desc, nullptr, &swapchain1); FAILED(result) || FAILED(swapchain1.As(&created)))
         {
            Log(reshade::log::level::error, "Streamline's swapchain creation returned 0x%08X", unsigned(result));
            Fail("Streamline couldn't create the swapchain");
            return nullptr;
         }
         options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
         reflex_options.mode = sl::ReflexMode::eLowLatency; // DLSS-G doesn't run without it
         if (const sl::Result result = dlssg_set_options(viewport, options); result != sl::Result::eOk)
         {
            Fail("DLSS refused its settings", result);
            return nullptr;
         }
         if (const sl::Result result = reflex_set_options(reflex_options); result != sl::Result::eOk)
         {
            Fail("Streamline refused Reflex", result);
            return nullptr;
         }
         queue = game_queue;
         swapchain = created.Get();
         return created;
      }

      bool Prepare(ID3D12GraphicsCommandList* list, const PrepareDesc& desc) override
      {
         if (!swapchain)
         {
            return false;
         }
         const sl::FrameToken& token = GetToken(desc.frame_id);
         sl::float4x4 view, view_to_world;
         sl::Constants constants = {};
         std::memcpy(&view, desc.view, sizeof(view));
         std::memcpy(&constants.cameraViewToClip, desc.projection, sizeof(desc.projection));
         sl::matrixOrthoNormalInvert(view_to_world, view);
         sl::matrixFullInvert(constants.clipToCameraView, constants.cameraViewToClip);
         const bool reset = NeedsReset(desc) || options.mode == sl::DLSSGMode::eOff;
         sl::float4x4 view_to_previous_view, clip_to_previous_view;
         sl::calcCameraToPrevCamera(view_to_previous_view, view_to_world, (reset ? view_to_world : previous_view_to_world));
         sl::matrixMul(clip_to_previous_view, constants.clipToCameraView, view_to_previous_view);
         sl::matrixMul(constants.clipToPrevClip, clip_to_previous_view, (reset ? constants.cameraViewToClip : previous_projection));
         sl::matrixFullInvert(constants.prevClipToClip, constants.clipToPrevClip);
         previous_view_to_world = view_to_world;
         previous_projection = constants.cameraViewToClip;

         const CameraVectors camera = GetCameraVectors(desc);
         constants.jitterOffset = {desc.jitter_x, desc.jitter_y};
         // Streamline wants the motion in the render size's UV
         constants.mvecScale = {desc.mvs_x_scale / float(desc.render_width), desc.mvs_y_scale / float(desc.render_height)};
         constants.cameraPinholeOffset = {0.f, 0.f};
         constants.cameraRight = {camera.right[0], camera.right[1], camera.right[2]};
         constants.cameraUp = {camera.up[0], camera.up[1], camera.up[2]};
         constants.cameraFwd = {camera.forward[0], camera.forward[1], camera.forward[2]};
         constants.cameraPos = {camera.position[0], camera.position[1], camera.position[2]};
         constants.cameraNear = desc.near_plane;
         constants.cameraFar = desc.far_plane;
         constants.cameraFOV = desc.vert_fov;
         constants.cameraAspectRatio = std::abs(desc.projection[5] / desc.projection[0]);
         constants.depthInverted = (desc.inverted_depth ? sl::Boolean::eTrue : sl::Boolean::eFalse);
         constants.cameraMotionIncluded = sl::Boolean::eTrue;
         constants.motionVectors3D = sl::Boolean::eFalse;
         constants.motionVectorsJittered = (desc.mvs_jittered ? sl::Boolean::eTrue : sl::Boolean::eFalse);
         constants.reset = (reset ? sl::Boolean::eTrue : sl::Boolean::eFalse);
         if (set_constants(constants, token, viewport) != sl::Result::eOk)
         {
            return false;
         }

         // "eOnlyValidNow" copies them on this list. NVIDIA recommends "eValidUntilPresent" whenever it's possible.
         const sl::ResourceLifecycle lifecycle = (desc.inputs_last_until_present ? sl::ResourceLifecycle::eValidUntilPresent : sl::ResourceLifecycle::eOnlyValidNow);
         sl::Resource depth(sl::ResourceType::eTex2d, desc.depth, INPUT_READ_STATE);
         sl::Resource motion_vectors(sl::ResourceType::eTex2d, desc.motion_vectors, INPUT_READ_STATE);
         const sl::Extent extent = {.width = desc.render_width, .height = desc.render_height};
         const sl::ResourceTag tags[] = {
            {&depth, sl::kBufferTypeDepth, lifecycle, &extent},
            {&motion_vectors, sl::kBufferTypeMotionVectors, lifecycle, &extent},
         };
         if (set_tag_for_frame(token, viewport, tags, uint32_t(std::size(tags)), list) != sl::Result::eOk)
         {
            return false;
         }
         last_prepared_frame_id = desc.frame_id;
         return true;
      }

      const char* Configure(const PresentDesc& desc) override
      {
         if (!swapchain)
         {
            return "DLSS has no swapchain";
         }
         // Of the presents since the last call
         if (sl::DLSSGState state = {}; dlssg_get_state(viewport, state, nullptr) == sl::Result::eOk)
         {
            if (state.numFramesActuallyPresented > 1)
            {
               stats.generated += state.numFramesActuallyPresented - 1;
            }
            // The runtime's answer, not a list of GPUs. It can still be 0 at the first presents.
            const uint32_t max_multiplier = (std::clamp)(state.numFramesToGenerateMax + 1, 2u, MAX_MULTIPLIER);
            const bool dynamic = state.bIsDynamicMFGSupported == sl::Boolean::eTrue;
            if (max_multiplier != limits.max_multiplier || dynamic != limits.dynamic)
            {
               limits.max_multiplier = max_multiplier;
               limits.dynamic = dynamic;
               Log(reshade::log::level::info, "DLSS can show up to %u frames per rendered one here, Dynamic is %s", limits.max_multiplier, limits.dynamic ? "supported" : "not supported");
            }
            if (options.mode != sl::DLSSGMode::eOff && state.status != sl::DLSSGStatus::eOk)
            {
               failed_status = state.status;
               Log(reshade::log::level::error, "DLSS stopped generating (status 0x%X)", unsigned(state.status));
            }
         }
         stats.real++;

         const char* reason = nullptr;
         DXGI_SWAP_CHAIN_DESC1 swapchain_desc = {};
         swapchain->GetDesc1(&swapchain_desc);
         if (!desc.generate)
         {
            failed_status = sl::DLSSGStatus::eOk; // Tried again once it's asked to generate
         }
         else if (desc.encoding == ColorEncoding::SCRGB || swapchain_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
         {
            reason = SCRGB_FAILURE;
         }
         else
         {
            reason = DescribeStatus(failed_status);
         }

         const sl::FrameToken& token = GetToken(desc.frame_id);
         bool generate = desc.generate && !reason && desc.frame_id == last_prepared_frame_id;
         if (generate)
         {
            // Read after the present returns, but the game's queue waits for it on the GPU. A null one is fine.
            sl::Resource hudless(sl::ResourceType::eTex2d, desc.hudless, D3D12_RESOURCE_STATE_COMMON);
            const sl::ResourceTag tag(&hudless, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent);
            if (set_tag_for_frame(token, viewport, &tag, 1, nullptr) != sl::Result::eOk)
            {
               reason = "Streamline refused the frame";
               generate = false;
            }
         }
         sl::DLSSGMode mode = sl::DLSSGMode::eOff;
         uint32_t generated_frames = options.numFramesToGenerate;
         float target_fps = options.dynamicTargetFrameRate;
         uint32_t frame_limit_us = 0;
         frame_limit_ms = 0.0;
         if (generate)
         {
            const uint32_t multiplier = limits.Clamp(desc.multiplier);
            const bool dynamic = multiplier == DYNAMIC_MULTIPLIER;
            mode = (dynamic ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eOn);
            generated_frames = (dynamic ? 1 : multiplier - 1); // Dynamic ignores it
            target_fps = (dynamic ? desc.dynamic_target_fps : 0.f);
            // Dynamic only works with Reflex's limiter, which Display Commander replaces unless its Reflex mode is "Game Defaults"
            if (dynamic)
            {
               frame_limit_us = desc.GetFrameLimitUs();
            }
            else
            {
               frame_limit_ms = desc.GetRenderedFrameLimitMs(multiplier);
            }
         }
         if (!SetMode(mode, generated_frames, target_fps))
         {
            reason = "DLSS refused its settings";
         }
         const sl::ReflexMode reflex_mode = (wanted_boost ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency);
         if (reflex_mode != reflex_options.mode || frame_limit_us != reflex_options.frameLimitUs)
         {
            reflex_options.mode = reflex_mode;
            reflex_options.frameLimitUs = frame_limit_us;
            reflex_set_options(reflex_options);
         }
         pcl_set_marker(sl::PCLMarker::eSimulationEnd, token);
         pcl_set_marker(sl::PCLMarker::eRenderSubmitEnd, token);
         pcl_set_marker(sl::PCLMarker::ePresentStart, token); // Also tells DLSS-G which frame's constants and tags this present has
         presenting_frame_id = desc.frame_id;
         return reason;
      }

      void FinishPresent(bool boost) override
      {
         // Only the markers, the tokens and the sleep are thread safe, so "Configure()" applies the boost
         wanted_boost = boost;
         const uint64_t frame_id = presenting_frame_id.exchange(0);
         if (frame_id == 0)
         {
            return;
         }
         pcl_set_marker(sl::PCLMarker::ePresentEnd, GetToken(frame_id));
         limiter.Wait(frame_limit_ms);
         reflex_sleep(GetToken(frame_id + 1));
         const sl::FrameToken& next_token = GetToken(frame_id + 1);
         pcl_set_marker(sl::PCLMarker::eSimulationStart, next_token);
         pcl_set_marker(sl::PCLMarker::eRenderSubmitStart, next_token);
      }

      void ReleaseFrameResources() override
      {
         if (!swapchain)
         {
            return;
         }
         SetMode(sl::DLSSGMode::eOff, options.numFramesToGenerate, options.dynamicTargetFrameRate);
         DrainQueue(queue.Get());
         // Streamline holds the tagged textures of the last frames, it drops the older ones itself
         for (uint64_t i = 0; i < 3; i++)
         {
            const sl::ResourceTag tags[] = {
               {nullptr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent},
               {nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent},
               {nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent},
            };
            set_tag_for_frame(GetToken(last_prepared_frame_id - i), viewport, tags, uint32_t(std::size(tags)), nullptr);
         }
         free_resources(sl::kFeatureDLSS_G, viewport);
         failed_status = sl::DLSSGStatus::eOk;
      }

      void DestroySwapchain() override
      {
         if (!swapchain)
         {
            return;
         }
         ReleaseFrameResources();
         // The driver would keep its sleep mode and limit under the next generator
         reflex_options.mode = sl::ReflexMode::eOff;
         reflex_options.frameLimitUs = 0;
         reflex_set_options(reflex_options);
         presenting_frame_id = 0;
         swapchain = nullptr;
         queue.Reset();
      }

      bool OwnsLatency() const override
      {
         return true;
      }

   private:
      static constexpr const char* SCRGB_FAILURE = "DLSS frame generation needs HDR to be on in Windows"; // An HDR10 or 8 bit SDR swapchain works
      static constexpr const char* DEVICE_FAILURE = "The game changed its graphics device, restart it for DLSS frame generation";
      // On the device: the queue Streamline runs on. It holds both for as long as the process lives (even if the addon is reloaded), as Streamline keeps using them.
      static constexpr GUID STREAMLINE_QUEUE_GUID = {0x5b0c6f0e, 0x91d4, 0x4c0b, {0x9a, 0x37, 0x2e, 0x64, 0xf1, 0x08, 0xd3, 0x5c}};

      // Once per process, and never shut down: that would shut down the super resolution's NGX too. So Streamline outlives the generator and the addon, and
      // gets no log callback into it (it writes its own "sl.log" next to its dlls).
      bool StartStreamline(ID3D12CommandQueue* game_queue)
      {
         Microsoft::WRL::ComPtr<ID3D12Device> device;
         if (FAILED(game_queue->GetDevice(IID_PPV_ARGS(&device))))
         {
            return Fail("Streamline refused the graphics device");
         }
         wchar_t path[MAX_PATH] = {};
         GetModuleFileNameW(nullptr, path, MAX_PATH);
         std::wstring directory = path;
         // Not next to the exe: NGX loads every feature dll it finds there, "nvngx_dlssg.dll" broke the super resolution's NGX
         directory = directory.substr(0, directory.find_last_of(L'\\')) + L"\\Streamline";
         const HMODULE interposer = LoadLibraryExW((directory + L"\\sl.interposer.dll").c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
         if (!interposer)
         {
            return Fail("The Streamline files are missing next to the game's executable");
         }
         auto* const init = reinterpret_cast<PFun_slInit*>(GetProcAddress(interposer, "slInit"));
         auto* const is_feature_supported = reinterpret_cast<PFun_slIsFeatureSupported*>(GetProcAddress(interposer, "slIsFeatureSupported"));
         auto* const set_d3d_device = reinterpret_cast<PFun_slSetD3DDevice*>(GetProcAddress(interposer, "slSetD3DDevice"));
         auto* const get_feature_function = reinterpret_cast<PFun_slGetFeatureFunction*>(GetProcAddress(interposer, "slGetFeatureFunction"));
         auto* const get_feature_version = reinterpret_cast<PFun_slGetFeatureVersion*>(GetProcAddress(interposer, "slGetFeatureVersion"));
         upgrade_interface = reinterpret_cast<PFun_slUpgradeInterface*>(GetProcAddress(interposer, "slUpgradeInterface"));
         get_new_frame_token = reinterpret_cast<PFun_slGetNewFrameToken*>(GetProcAddress(interposer, "slGetNewFrameToken"));
         set_constants = reinterpret_cast<PFun_slSetConstants*>(GetProcAddress(interposer, "slSetConstants"));
         set_tag_for_frame = reinterpret_cast<PFun_slSetTagForFrame*>(GetProcAddress(interposer, "slSetTagForFrame"));
         free_resources = reinterpret_cast<PFun_slFreeResources*>(GetProcAddress(interposer, "slFreeResources"));
         if (!init || !is_feature_supported || !set_d3d_device || !get_feature_function || !get_feature_version || !upgrade_interface || !get_new_frame_token || !set_constants || !set_tag_for_frame || !free_resources)
         {
            return Fail("The Streamline files are of another version");
         }

         // D3D12 has one device per adapter, so a recreated one is this one again
         Microsoft::WRL::ComPtr<ID3D12CommandQueue> streamline_queue;
         if (UINT size = sizeof(ID3D12CommandQueue*); SUCCEEDED(device->GetPrivateData(STREAMLINE_QUEUE_GUID, &size, streamline_queue.GetAddressOf())))
         {
            // DLSS-G only synchronizes with the first queue: with another one it reads frames that are still being rendered
            if (streamline_queue.Get() != game_queue)
            {
               return Fail(DEVICE_FAILURE);
            }
         }
         else
         {
            const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
            const wchar_t* plugin_paths[] = {directory.c_str()};
            sl::Preferences preferences = {};
            preferences.pathsToPlugins = plugin_paths;
            preferences.numPathsToPlugins = uint32_t(std::size(plugin_paths));
            preferences.pathToLogsAndData = directory.c_str();
            preferences.flags = sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
            preferences.featuresToLoad = features;
            preferences.numFeaturesToLoad = uint32_t(std::size(features));
            preferences.engineVersion = "1.0";
            preferences.projectId = "d8238c51-1f2f-438d-a309-38c16e33c716"; // Luma's (Source/Core/dlss/DLSS.cpp)
            state.started_streamline = true;
            // Also ok if an earlier try stopped before the device, an error if it runs on another one
            if (const sl::Result result = init(preferences, sl::kSDKVersion); result != sl::Result::eOk)
            {
               return Fail((result == sl::Result::eErrorInitNotCalled ? DEVICE_FAILURE : (result == sl::Result::eErrorNoPlugins ? "The Streamline files are missing next to the game's executable" : "Streamline couldn't start")), result);
            }
            LUID luid = device->GetAdapterLuid();
            sl::AdapterInfo adapter = {};
            adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
            adapter.deviceLUIDSizeInBytes = sizeof(luid);
            if (const sl::Result result = is_feature_supported(sl::kFeatureDLSS_G, adapter); result != sl::Result::eOk)
            {
               switch (result)
               {
               case sl::Result::eErrorOSDisabledHWS:
                  return Fail("Hardware-accelerated GPU scheduling is off in Windows", result);
               case sl::Result::eErrorDriverOutOfDate:
                  return Fail("The graphics driver is too old for DLSS frame generation", result);
               case sl::Result::eErrorFeatureMissing:
                  return Fail("The Streamline files are missing next to the game's executable", result);
               default:
                  return Fail("This graphics card doesn't support DLSS frame generation", result);
               }
            }
            if (const sl::Result result = set_d3d_device(device.Get()); result != sl::Result::eOk)
            {
               return Fail("Streamline refused the graphics device", result);
            }
            device->SetPrivateDataInterface(STREAMLINE_QUEUE_GUID, game_queue);
         }

         // They exist once the device is set
         const auto import_function = [&](sl::Feature feature, const char* name, auto** function)
         {
            void* address = nullptr;
            const sl::Result result = get_feature_function(feature, name, address);
            *function = reinterpret_cast<std::remove_reference_t<decltype(*function)>>(address);
            return result == sl::Result::eOk && address;
         };
         if (!import_function(sl::kFeatureDLSS_G, "slDLSSGSetOptions", &dlssg_set_options) || !import_function(sl::kFeatureDLSS_G, "slDLSSGGetState", &dlssg_get_state) ||
             !import_function(sl::kFeatureReflex, "slReflexSetOptions", &reflex_set_options) || !import_function(sl::kFeatureReflex, "slReflexSleep", &reflex_sleep) ||
             !import_function(sl::kFeaturePCL, "slPCLSetMarker", &pcl_set_marker))
         {
            return Fail("Streamline couldn't start DLSS frame generation");
         }
         if (sl::FeatureVersion feature_version = {}; get_feature_version(sl::kFeatureDLSS_G, feature_version) == sl::Result::eOk)
         {
            version = feature_version.versionNGX.toStr();
         }
         return true;
      }

      // Always returns false, so the callers can return it
      bool Fail(const char* reason, sl::Result result = sl::Result::eOk)
      {
         failure = reason;
         Log(reshade::log::level::error, "%s (Streamline's result %d, see Streamline\\sl.log), so frame generation is off", reason, int(result));
         return false;
      }

      static const char* DescribeStatus(sl::DLSSGStatus status)
      {
         if (status == sl::DLSSGStatus::eOk)
         {
            return nullptr;
         }
         if (status & sl::DLSSGStatus::eFailResolutionTooLow)
         {
            return "The resolution is too low for DLSS frame generation";
         }
         if (status & sl::DLSSGStatus::eFailHDRFormatNotSupported)
         {
            return SCRGB_FAILURE;
         }
         if (status & sl::DLSSGStatus::eFailReflexNotDetectedAtRuntime)
         {
            return "DLSS frame generation doesn't see Reflex running";
         }
         if (status & sl::DLSSGStatus::eFailCommonConstantsInvalid)
         {
            return "DLSS frame generation refused the camera's data";
         }
         return "DLSS frame generation failed";
      }

      // Applies from the next present. Streamline warns about a repeated call.
      bool SetMode(sl::DLSSGMode mode, uint32_t generated_frames, float target_fps)
      {
         if (options.mode == mode && options.numFramesToGenerate == generated_frames && options.dynamicTargetFrameRate == target_fps)
         {
            return true;
         }
         options.mode = mode;
         options.numFramesToGenerate = generated_frames;
         options.dynamicTargetFrameRate = target_fps;
         return dlssg_set_options(viewport, options) == sl::Result::eOk;
      }

      const sl::FrameToken& GetToken(uint64_t frame_id) const
      {
         const uint32_t index = uint32_t(frame_id);
         sl::FrameToken* token = nullptr;
         get_new_frame_token(token, &index);
         return *token;
      }

      PFun_slUpgradeInterface* upgrade_interface = nullptr;
      PFun_slGetNewFrameToken* get_new_frame_token = nullptr;
      PFun_slSetConstants* set_constants = nullptr;
      PFun_slSetTagForFrame* set_tag_for_frame = nullptr;
      PFun_slFreeResources* free_resources = nullptr;
      PFun_slDLSSGSetOptions* dlssg_set_options = nullptr;
      PFun_slDLSSGGetState* dlssg_get_state = nullptr;
      PFun_slReflexSetOptions* reflex_set_options = nullptr;
      PFun_slReflexSleep* reflex_sleep = nullptr;
      PFun_slPCLSetMarker* pcl_set_marker = nullptr;

      Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
      IDXGISwapChain4* swapchain = nullptr; // Borrowed, "ReleaseFrameResources()" comes before its last release
      const sl::ViewportHandle viewport = sl::ViewportHandle(0);
      sl::DLSSGOptions options;
      sl::ReflexOptions reflex_options;
      sl::DLSSGStatus failed_status = sl::DLSSGStatus::eOk;
      sl::float4x4 previous_view_to_world, previous_projection;
      std::atomic<uint64_t> presenting_frame_id = 0; // From "Configure()" to "FinishPresent()"
      std::atomic<bool> wanted_boost = false;
      double frame_limit_ms = 0.0; // From "Configure()" to "FinishPresent()"
      FrameLimiter limiter;
   };
} // namespace FrameGeneration
