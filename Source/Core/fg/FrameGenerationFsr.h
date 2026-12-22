#pragma once

// FSR frame generation (the FidelityFX API: FSR 4 on RDNA4, else 3.1): the dll's swapchain proxy owns the presents and their pacing, the
// frame generation context interpolates from the proxy's callback.
#include "FrameGeneration.h"

#include "api/include/dx12/ffx_api_dx12.h"
#include "framegeneration/include/ffx_framegeneration.h"
#include "framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace FrameGeneration
{
   class FsrGenerator : public Generator
   {
   public:
      // Null if this PC may run it, else why not (a literal, for the UI)
      static const char* GetUnavailableReason(const std::filesystem::path& directory)
      {
         return GetFsrUnavailableReason(directory);
      }

      ~FsrGenerator() override
      {
         DestroySwapchain();
         if (module)
         {
            FreeLibrary(module);
         }
      }

      Microsoft::WRL::ComPtr<IDXGISwapChain4> CreateSwapchain(IDXGIFactory2* factory, ID3D12CommandQueue* game_queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc) override
      {
         if (!LoadApi())
         {
            return nullptr;
         }
         if (FAILED(game_queue->GetDevice(IID_PPV_ARGS(&device))))
         {
            failure = "The game's queue has no device";
            return nullptr;
         }
         queue = game_queue;
         swapchain_desc = desc;
         if (fullscreen_desc)
         {
            swapchain_fullscreen_desc = *fullscreen_desc;
         }
         swapchain_version = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12}, .version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION};
         Microsoft::WRL::ComPtr<IDXGISwapChain4> created;
         swapchain_create = {
            .header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12, .pNext = &swapchain_version.header},
            .swapchain = created.GetAddressOf(),
            .hwnd = window,
            .desc = &swapchain_desc,
            .fullscreenDesc = (fullscreen_desc ? &swapchain_fullscreen_desc : nullptr),
            .dxgiFactory = factory,
            .gameQueue = game_queue,
         };
         const ffxReturnCode_t result = create_context(&swapchain_context, &swapchain_create.header, nullptr);
         if (result != FFX_API_RETURN_OK || !created)
         {
            swapchain_context = nullptr;
            failure = "FSR refused to create the swapchain";
            Log(reshade::log::level::error, "FSR refused to create the swapchain (%u), so frame generation is off", result);
            return nullptr;
         }
         swapchain = created.Get();
#if DEVELOPMENT
         char dump_path[MAX_PATH] = {};
         if (GetEnvironmentVariableA("LUMA_FG_DUMP", dump_path, MAX_PATH))
         {
            dump.directory = dump_path;
         }
#endif
         return created;
      }

      bool Prepare(ID3D12GraphicsCommandList* list, const PrepareDesc& desc) override
      {
         // The context is only made at present, where nothing records with the old one and the encoding is known
         wanted_flags = (wanted_flags & (FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT)) | (desc.inverted_depth ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0) | (desc.mvs_jittered ? FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION : 0);
         wanted_render_size = {desc.render_width, desc.render_height};
         if (NeedsNewContext() || !context)
         {
            return false;
         }
         // FSR 4 needs each frame configured before it's prepared. What it will be is only known at present, so it's taken as the last one,
         // and "Configure()" corrects it there if it changed.
         PresentDesc expected = configured;
         expected.frame_id = desc.frame_id;
         if (!ConfigureFrame(expected))
         {
            return false;
         }

         ffxDispatchDescFrameGenerationPrepareV2 prepare = {
            .header = {.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2},
            .frameID = desc.frame_id,
            .commandList = list,
            .renderSize = wanted_render_size,
            .jitterOffset = {desc.jitter_x, desc.jitter_y}, // As the FSR upscaler gets it
            .motionVectorScale = {desc.mvs_x_scale, desc.mvs_y_scale},
            .frameTimeDelta = desc.frame_ms,
            .reset = NeedsReset(desc),
            // Swapped for an inverted depth, as the super resolution does
            .cameraNear = (desc.inverted_depth ? desc.far_plane : desc.near_plane),
            .cameraFar = (desc.inverted_depth ? desc.near_plane : desc.far_plane),
            .cameraFovAngleVertical = desc.vert_fov,
            .viewSpaceToMetersFactor = desc.view_space_to_meters,
            .depth = ffxApiGetResourceDX12(desc.depth, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ),
            .motionVectors = ffxApiGetResourceDX12(desc.motion_vectors, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ),
         };
         const CameraVectors camera = GetCameraVectors(desc);
         std::copy_n(camera.right, 3, prepare.cameraRight);
         std::copy_n(camera.up, 3, prepare.cameraUp);
         std::copy_n(camera.forward, 3, prepare.cameraForward);
         std::copy_n(camera.position, 3, prepare.cameraPosition);
         if (dispatch(&context, &prepare.header) != FFX_API_RETURN_OK)
         {
            return false;
         }
         last_prepared_frame_id = desc.frame_id;
         return true;
      }

      const char* Configure(const PresentDesc& desc) override
      {
         frame_limit_ms = 0.0;
         if (!swapchain)
         {
            return "FSR has no swapchain";
         }
         // By the encoding, not the format: SDR can be presented in a 10 bit swapchain too
         wanted_flags = (desc.encoding == ColorEncoding::SRGB ? wanted_flags & ~FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : wanted_flags | FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE);
         wanted_flags = (desc.async_compute ? wanted_flags | FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT : wanted_flags & ~FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT);
         if (wanted_render_size.width != 0 && NeedsNewContext())
         {
            CreateContext();
         }
         if (!context)
         {
            return creation_failed ? "FSR refused to create the frame generation" : nullptr; // Without a failure nothing was prepared yet, the proxy presents as it is
         }
         PresentDesc actual = desc;
         actual.generate = desc.generate && desc.frame_id == last_prepared_frame_id;
         actual.hudless = (actual.generate ? desc.hudless : nullptr);
         const bool is_configured = actual.frame_id == configured.frame_id && actual.generate == configured.generate && actual.hudless == configured.hudless && actual.debug_flags == configured.debug_flags;
         if (is_configured)
         {
            configured = actual; // The callback reads the encoding and the nits from it
         }
         else if (!ConfigureFrame(actual))
         {
            return "FSR refused the frame";
         }
         if (desc.generate)
         {
            frame_limit_ms = desc.GetRenderedFrameLimitMs(2);
         }
         stats.real++;
         return nullptr;
      }

      // FSR has no limiter
      void FinishPresent(bool) override
      {
         limiter.Wait(frame_limit_ms);
      }

      void ReleaseFrameResources() override
      {
         // The next context is only made once the game prepares again
         wanted_render_size = {};
         creation_failed = false;
         if (!context)
         {
            return;
         }
         // Disabled, with the callbacks and the HUD-less color cleared, before the context goes
         ffxConfigureDescFrameGeneration configure_desc = MakeConfigureDesc();
         configure_desc.frameGenerationCallback = nullptr;
         configure_desc.frameGenerationCallbackUserContext = nullptr;
         configure(&context, &configure_desc.header);
         ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait = {.header = {.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12}};
         dispatch(&swapchain_context, &wait.header);
         DrainQueue(queue.Get());
         destroy_context(&context, nullptr);
         context = nullptr;
         configured = {}; // The context doesn't need its HUD-less color anymore
#if DEVELOPMENT
         if (!dump.directory.empty())
         {
            dump.Write();
            dump.Reset();
         }
#endif
      }

      void DestroySwapchain() override
      {
         if (swapchain_context)
         {
            ReleaseFrameResources();
            destroy_context(&swapchain_context, nullptr);
            swapchain_context = nullptr;
         }
         swapchain = nullptr;
         queue.Reset();
         device.Reset();
      }

   private:
      bool LoadApi()
      {
         // The game's folder holds the loader and the dlls it loads. The super resolution shares it.
         module = LoadLibraryExW(L"amd_fidelityfx_loader_dx12.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
         if (!module)
         {
            failure = "amd_fidelityfx_loader_dx12.dll didn't load";
            Log(reshade::log::level::error, "amd_fidelityfx_loader_dx12.dll not found next to the game's executable, so frame generation is off");
            return false;
         }
         create_context = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module, "ffxCreateContext"));
         destroy_context = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(module, "ffxDestroyContext"));
         configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module, "ffxConfigure"));
         dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module, "ffxDispatch"));
         query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(module, "ffxQuery"));
         if (!create_context || !destroy_context || !configure || !dispatch || !query)
         {
            failure = "The FSR files are of another version";
            Log(reshade::log::level::error, "The FidelityFX loader lacks its entry points, so frame generation is off");
            return false;
         }
#if DEVELOPMENT
         ffxConfigureDescGlobalDebug1 debug_desc = {};
         debug_desc.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG1;
         debug_desc.fpMessage = [](uint32_t type, const wchar_t* message)
         {
            Log(type == FFX_API_MESSAGE_TYPE_ERROR ? reshade::log::level::error : reshade::log::level::warning, "FFX: %ls", message ? message : L"");
         };
         debug_desc.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
         configure(nullptr, &debug_desc.header);
#endif
         return true;
      }

      // The last prepared frame's inputs or the presented encoding changed, or there is none yet. A refused one isn't tried again with the same ones.
      bool NeedsNewContext() const
      {
         return (!context && !creation_failed) || wanted_flags != context_flags || wanted_render_size.width != generation_create.maxRenderSize.width || wanted_render_size.height != generation_create.maxRenderSize.height;
      }

      // For the swapchain's current size and format, and the last prepared frame's inputs
      void CreateContext()
      {
         const FfxApiDimensions2D render_size = wanted_render_size;
         ReleaseFrameResources();
         wanted_render_size = render_size;
         DXGI_SWAP_CHAIN_DESC1 desc = {};
         swapchain->GetDesc1(&desc);
         context_flags = wanted_flags;
         backend = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, .pNext = &generation_version.header}, .device = device.Get()};
         generation_version = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, .pNext = &hudless_create.header}, .version = FFX_FRAMEGENERATION_VERSION};
         hudless_create = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS}, .hudlessBackBufferFormat = ffxApiGetSurfaceFormatDX12(desc.Format)};
         generation_create = {
            .header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, .pNext = &backend.header},
            .flags = context_flags,
            .displaySize = {desc.Width, desc.Height},
            .maxRenderSize = wanted_render_size,
            .backBufferFormat = ffxApiGetSurfaceFormatDX12(desc.Format),
         };
#if DEVELOPMENT
         generation_create.flags |= FFX_FRAMEGENERATION_ENABLE_DEBUG_CHECKING;
#endif
         if (const ffxReturnCode_t result = create_context(&context, &generation_create.header, nullptr); result != FFX_API_RETURN_OK)
         {
            context = nullptr;
            creation_failed = true;
            Log(reshade::log::level::error, "FSR refused to create the frame generation (%u)", result);
            return;
         }
         last_prepared_frame_id = UINT64_MAX - 1; // This frame may have been prepared, but with the last context
         // Of the provider the dll picked for this GPU, not of the dll. The name points into the dll.
         ffxQueryGetProviderVersion provider_query = {.header = {.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION}};
         if (query(&context, &provider_query.header) == FFX_API_RETURN_OK && provider_query.versionName && version != provider_query.versionName)
         {
            version = provider_query.versionName;
            Log(reshade::log::level::info, "FSR frame generation %s", version.c_str());
         }
#if DEVELOPMENT
         Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
         if (!dump.directory.empty() && (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer))) || !dump.Create(device.Get(), buffer.Get())))
         {
            dump.directory.clear();
         }
#endif
      }

      ffxConfigureDescFrameGeneration MakeConfigureDesc()
      {
         return {
            .header = {.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION},
            .swapChain = swapchain,
            .frameGenerationCallback = DispatchCallback,
            .frameGenerationCallbackUserContext = this,
         };
      }

      bool ConfigureFrame(const PresentDesc& desc)
      {
         ffxConfigureDescFrameGeneration configure_desc = MakeConfigureDesc();
         configure_desc.frameGenerationEnabled = desc.generate;
         configure_desc.allowAsyncWorkloads = (context_flags & FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT) != 0;
         configure_desc.HUDLessColor = (desc.hudless ? ffxApiGetResourceDX12(desc.hudless, FFX_API_RESOURCE_STATE_COMMON) : FfxApiResource{});
         configure_desc.flags = desc.debug_flags & ~uint32_t(FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY); // It would unhook the swapchain
         configure_desc.generationRect = {0, 0, int32_t(generation_create.displaySize.width), int32_t(generation_create.displaySize.height)};
         configure_desc.frameID = desc.frame_id;
         // A present callback replaces the proxy's own copy into its swapchain buffer (it is only set to read frames back)
#if DEVELOPMENT
         if (!dump.directory.empty())
         {
            configure_desc.presentCallback = PresentCallback;
            configure_desc.presentCallbackUserContext = this;
         }
#endif
         if (configure(&context, &configure_desc.header) != FFX_API_RETURN_OK)
         {
            return false;
         }
         configured = desc;
         return true;
      }

      // On the thread that presents, from the proxy's "Present()"
      static ffxReturnCode_t DispatchCallback(ffxDispatchDescFrameGeneration* params, void* user_context)
      {
         auto* const self = static_cast<FsrGenerator*>(user_context);
         // The game's threads may already record the next frame's "Prepare()"
         const std::lock_guard lock(state.mutex);
         const ColorEncoding encoding = self->configured.encoding;
         params->backbufferTransferFunction = (encoding == ColorEncoding::PQ ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ : (encoding == ColorEncoding::SCRGB ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB));
         params->minMaxLuminance[0] = 0.f;
         params->minMaxLuminance[1] = self->configured.max_nits;
         const ffxReturnCode_t result = self->dispatch(&self->context, &params->header);
         if (result == FFX_API_RETURN_OK)
         {
            self->stats.generated += params->numGeneratedFrames;
         }
         return result;
      }

#if DEVELOPMENT
      // FidelityFX's resource states as D3D12's
      static D3D12_RESOURCE_STATES ToD3D12State(uint32_t state)
      {
         D3D12_RESOURCE_STATES result = D3D12_RESOURCE_STATE_COMMON;
         if (state & FFX_API_RESOURCE_STATE_UNORDERED_ACCESS)
            result |= D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
         if (state & FFX_API_RESOURCE_STATE_COMPUTE_READ)
            result |= D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
         if (state & FFX_API_RESOURCE_STATE_PIXEL_READ)
            result |= D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
         if (state & FFX_API_RESOURCE_STATE_COPY_SRC)
            result |= D3D12_RESOURCE_STATE_COPY_SOURCE;
         if (state & FFX_API_RESOURCE_STATE_COPY_DEST)
            result |= D3D12_RESOURCE_STATE_COPY_DEST;
         if (state & FFX_API_RESOURCE_STATE_INDIRECT_ARGUMENT)
            result |= D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
         if (state & FFX_API_RESOURCE_STATE_RENDER_TARGET)
            result |= D3D12_RESOURCE_STATE_RENDER_TARGET;
         if (state & FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT)
            result |= D3D12_RESOURCE_STATE_DEPTH_WRITE;
         return result; // COMMON and PRESENT are both 0
      }

      // Development: "LUMA_FG_DUMP=<dir>" reads back a few of the presented frames, real and generated (the offline test checks them)
      struct Dump
      {
         static constexpr uint32_t skipped = 30; // Presents before the first one kept (the generator settles)
         static constexpr uint32_t kept = 12;

         struct Entry
         {
            uint32_t sequence = 0;
            uint64_t frame_id = 0;
            bool generated = false;
         };

         std::string directory;
         Microsoft::WRL::ComPtr<ID3D12Resource> readback[kept];
         D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
         uint32_t rows = 0;
         uint64_t row_size = 0;
         std::atomic<uint32_t> presents = 0;
         std::mutex mutex;
         std::vector<Entry> entries;

         bool Create(ID3D12Device* device, ID3D12Resource* swapchain_buffer)
         {
            const D3D12_RESOURCE_DESC texture_desc = swapchain_buffer->GetDesc();
            uint64_t total = 0;
            UINT row_count = 0;
            device->GetCopyableFootprints(&texture_desc, 0, 1, 0, &footprint, &row_count, &row_size, &total);
            rows = row_count;
            const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
            const D3D12_RESOURCE_DESC buffer = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
               .Width = total,
               .Height = 1,
               .DepthOrArraySize = 1,
               .MipLevels = 1,
               .SampleDesc = {.Count = 1},
               .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
            for (auto& resource : readback)
            {
               if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resource))))
                  return false;
            }
            return true;
         }

         void Reset()
         {
            entries.clear();
            presents = 0;
            for (auto& resource : readback)
               resource.Reset();
         }

         // After the GPU is done: the kept frames as tightly packed files, in the swapchain's format
         void Write()
         {
            for (const Entry& entry : entries)
            {
               const auto& frame_readback = readback[entry.sequence - skipped];
               char path[MAX_PATH] = {};
               snprintf(path, MAX_PATH, "%s\\fg_%03u_%s_f%llu.raw", directory.c_str(), entry.sequence, entry.generated ? "gen" : "real", (unsigned long long)entry.frame_id);
               void* mapped = nullptr;
               FILE* file = nullptr;
               if (SUCCEEDED(frame_readback->Map(0, nullptr, &mapped)) && (file = fopen(path, "wb")))
               {
                  for (uint32_t row = 0; row < rows; row++)
                  {
                     fwrite(static_cast<const char*>(mapped) + size_t(row) * footprint.Footprint.RowPitch, 1, size_t(row_size), file);
                  }
                  fclose(file);
               }
               frame_readback->Unmap(0, nullptr);
            }
            Log(reshade::log::level::info, "Dumped %zu frames of %u presents in %s", entries.size(), presents.load(), directory.c_str());
         }
      };

      // Copies the frame into the swapchain's buffer (what the proxy does without a callback) and keeps some of them
      static ffxReturnCode_t PresentCallback(ffxCallbackDescFrameGenerationPresent* params, void* user_context)
      {
         auto* const self = static_cast<FsrGenerator*>(user_context);
         auto* const list = static_cast<ID3D12GraphicsCommandList*>(params->commandList);
         auto* const source = static_cast<ID3D12Resource*>(params->currentBackBuffer.resource);
         auto* const target = static_cast<ID3D12Resource*>(params->outputSwapChainBuffer.resource);
         const D3D12_RESOURCE_STATES source_state = ToD3D12State(params->currentBackBuffer.state);
         const D3D12_RESOURCE_STATES target_state = ToD3D12State(params->outputSwapChainBuffer.state);
         Dump& dump = self->dump;
         const uint32_t sequence = dump.presents.fetch_add(1);
         const bool keep = sequence >= Dump::skipped && sequence < Dump::skipped + Dump::kept;

         D3D12_RESOURCE_BARRIER to_copy[2], from_copy[2];
         UINT count = 0;
         if (source_state != D3D12_RESOURCE_STATE_COPY_SOURCE && !(source == target && source_state == D3D12_RESOURCE_STATE_COPY_DEST))
         {
            to_copy[count] = MakeTransition(source, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            from_copy[count++] = MakeTransition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, source_state);
         }
         if (source != target && target_state != D3D12_RESOURCE_STATE_COPY_DEST)
         {
            to_copy[count] = MakeTransition(target, target_state, D3D12_RESOURCE_STATE_COPY_DEST);
            from_copy[count++] = MakeTransition(target, D3D12_RESOURCE_STATE_COPY_DEST, target_state);
         }
         if (count)
            list->ResourceBarrier(count, to_copy);
         if (source != target)
            list->CopyResource(target, source);
         if (keep)
         {
            const D3D12_TEXTURE_COPY_LOCATION destination = {
               .pResource = dump.readback[sequence - Dump::skipped].Get(), .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = dump.footprint};
            const D3D12_TEXTURE_COPY_LOCATION origin = {.pResource = source, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            list->CopyTextureRegion(&destination, 0, 0, 0, &origin, nullptr);
            const std::lock_guard lock(dump.mutex);
            dump.entries.push_back({.sequence = sequence, .frame_id = params->frameID, .generated = params->isGeneratedFrame});
         }
         if (count)
            list->ResourceBarrier(count, from_copy);
         return FFX_API_RETURN_OK;
      }

      Dump dump;
#endif

      HMODULE module = nullptr;
      PfnFfxCreateContext create_context = nullptr;
      PfnFfxDestroyContext destroy_context = nullptr;
      PfnFfxConfigure configure = nullptr;
      PfnFfxDispatch dispatch = nullptr;
      PfnFfxQuery query = nullptr;
      Microsoft::WRL::ComPtr<ID3D12Device> device;
      Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
      IDXGISwapChain4* swapchain = nullptr; // Borrowed, "ReleaseFrameResources()" comes before its last release

      uint32_t wanted_flags = 0; // The last prepared frame's, the context follows them at present
      FfxApiDimensions2D wanted_render_size = {};
      uint32_t context_flags = 0;
      bool creation_failed = false; // With "context_flags" and the size in "generation_create"
      PresentDesc configured;       // The context's last configuration
      double frame_limit_ms = 0.0;  // From "Configure()" to "FinishPresent()"
      FrameLimiter limiter;

      // The create descriptions, which the dll keeps pointing to until its contexts are destroyed
      DXGI_SWAP_CHAIN_DESC1 swapchain_desc = {};
      DXGI_SWAP_CHAIN_FULLSCREEN_DESC swapchain_fullscreen_desc = {};
      ffxCreateContextDescFrameGenerationSwapChainVersionDX12 swapchain_version = {};
      ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 swapchain_create = {};
      ffxCreateBackendDX12Desc backend = {};
      ffxCreateContextDescFrameGenerationVersion generation_version = {};
      ffxCreateContextDescFrameGenerationHudless hudless_create = {};
      ffxCreateContextDescFrameGeneration generation_create = {};
      ffxContext swapchain_context = nullptr;
      ffxContext context = nullptr;
   };
} // namespace FrameGeneration
