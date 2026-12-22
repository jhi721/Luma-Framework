#pragma once

// The helper's other job, for "Source/Core/fg/FrameGenerationBridge.h": it computes the generated frames of a 32-bit game with FSR or DLSS, into textures the game shows itself.
// Neither of them gets a swapchain. The protocol is in "FrameGenerationBridgeProtocol.h".
#include "../../Core/fg/FrameGenerationBridgeProtocol.h"
#include "../../Core/sr_bridge/D3D12SRRunner.h"
#include "../../Core/utils/system.h"

#include "api/include/dx12/ffx_api_dx12.h"
#include "framegeneration/include/ffx_framegeneration.h"
#include "nvsdk_ngx.h"
#include "nvsdk_ngx_helpers_dlssg_d3d.h"

#include <DirectXMath.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <utility>

namespace FrameGenerationHelper
{
   using Microsoft::WRL::ComPtr;
   using namespace FrameGenerationBridge;

   inline void Print(const char* format, ...)
   {
      va_list arguments;
      va_start(arguments, format);
      printf("[Luma Frame Generation] ");
      vprintf(format, arguments);
      printf("\n");
      fflush(stdout);
      va_end(arguments);
   }

   // Reads a whole struct from stdin. False once stdin ends.
   template <typename T>
   bool Read(T* value)
   {
      auto* bytes = reinterpret_cast<char*>(value);
      for (DWORD left = sizeof(T), count = 0; left > 0; left -= count, bytes += count)
      {
         if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), bytes, left, &count, nullptr) || count == 0)
         {
            return false;
         }
      }
      return true;
   }

   // All on a compute queue: on an AMD iGPU the direct one stalled behind the game's own work for up to a second, on NVIDIA they cost the same
   constexpr D3D12_COMMAND_LIST_TYPE QUEUE_TYPE = D3D12_COMMAND_LIST_TYPE_COMPUTE;
   constexpr D3D12_RESOURCE_STATES READ_STATE = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; // The only read state it has

   struct Gpu
   {
      static constexpr uint32_t LISTS = 4;

      ComPtr<ID3D12Device> device;
      ComPtr<ID3D12CommandQueue> queue;
      ComPtr<ID3D12Fence> fence;
      ComPtr<ID3D12CommandAllocator> allocators[LISTS];
      ComPtr<ID3D12GraphicsCommandList> list;
      uint64_t value = 0;

      bool Init(IDXGIAdapter1* adapter)
      {
         const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = QUEUE_TYPE, .Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH};
         if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))) || FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
         {
            return false;
         }
         for (ComPtr<ID3D12CommandAllocator>& allocator : allocators)
         {
            if (FAILED(device->CreateCommandAllocator(QUEUE_TYPE, IID_PPV_ARGS(&allocator))))
            {
               return false;
            }
         }
         return SUCCEEDED(device->CreateCommandList(0, QUEUE_TYPE, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))) && SUCCEEDED(list->Close());
      }

      void Wait(uint64_t wanted) const
      {
         if (fence->GetCompletedValue() < wanted)
         {
            fence->SetEventOnCompletion(wanted, nullptr); // Returns once it's reached
         }
      }

      ID3D12GraphicsCommandList* Open()
      {
         Wait(value + 1 - (std::min)(value + 1, uint64_t(LISTS)));
         ID3D12CommandAllocator* const allocator = allocators[value % LISTS].Get();
         allocator->Reset();
         list->Reset(allocator, nullptr);
         return list.Get();
      }

      void Execute()
      {
         list->Close();
         ID3D12CommandList* const lists[] = {list.Get()};
         queue->ExecuteCommandLists(1, lists);
         queue->Signal(fence.Get(), ++value);
      }
   };

   using SlotTextures = ComPtr<ID3D12Resource>[TEXTURE_COUNT];

   struct Fsr
   {
      ffxContext context = nullptr;
      PfnFfxConfigure configure = nullptr;
      PfnFfxDispatch dispatch = nullptr;
      Start start;

      bool Create(ID3D12Device* device, const Start& new_start, Reply* reply)
      {
         start = new_start;
         const HMODULE module = LoadLibraryExW(L"amd_fidelityfx_loader_dx12.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
         if (!module)
         {
            Print("amd_fidelityfx_loader_dx12.dll didn't load (error %u)", unsigned(GetLastError()));
            return false;
         }
         auto* const create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module, "ffxCreateContext"));
         auto* const query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(module, "ffxQuery"));
         configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module, "ffxConfigure"));
         dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module, "ffxDispatch"));
         if (!create || !query || !configure || !dispatch)
         {
            Print("The FidelityFX loader lacks its entry points");
            return false;
         }
         // The dll keeps pointing to them
         const uint32_t format = ffxApiGetSurfaceFormatDX12(DXGI_FORMAT(start.format));
         static ffxCreateContextDescFrameGenerationHudless hudless;
         static ffxCreateContextDescFrameGenerationVersion version;
         static ffxCreateBackendDX12Desc backend;
         static ffxCreateContextDescFrameGeneration generation;
         hudless = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS}, .hudlessBackBufferFormat = format};
         version = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, .pNext = &hudless.header}, .version = FFX_FRAMEGENERATION_VERSION};
         backend = {.header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12, .pNext = &version.header}, .device = device};
         generation = {
            .header = {.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, .pNext = &backend.header},
            .flags = uint32_t(FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT) | (start.hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0) | (start.inverted_depth ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0) |
                     (start.mvs_jittered ? FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION : 0),
            .displaySize = {start.width, start.height},
            .maxRenderSize = {start.input_width, start.input_height},
            .backBufferFormat = format,
         };
         if (const ffxReturnCode_t result = create(&context, &generation.header, nullptr); result != FFX_API_RETURN_OK)
         {
            Print("FSR refused to create the frame generation (%u)", result);
            return false;
         }
         ffxQueryGetProviderVersion provider = {.header = {.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION}};
         if (query(&context, &provider.header) == FFX_API_RETURN_OK && provider.versionName)
         {
            strncpy_s(reply->version_name, provider.versionName, _TRUNCATE);
         }
         return true;
      }

      bool Generate(ID3D12GraphicsCommandList* list, const Frame& frame, const SlotTextures& textures)
      {
         const auto read = [&](Texture texture)
         {
            return ffxApiGetResourceDX12(textures[texture].Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
         };
         const FfxApiRect2D rect = {0, 0, int32_t(start.width), int32_t(start.height)};
         ffxConfigureDescFrameGeneration config = {
            .header = {.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION},
            .frameGenerationEnabled = true,
            .allowAsyncWorkloads = true,
            .HUDLessColor = (frame.has_hudless ? read(HUDLESS) : FfxApiResource{}),
            .flags = frame.debug_flags | FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY, // There is no swapchain
            .generationRect = rect,
            .frameID = frame.n,
         };
         ffxDispatchDescFrameGenerationPrepareV2 prepare = {
            .header = {.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2},
            .frameID = frame.n,
            .flags = config.flags,
            .commandList = list,
            .renderSize = {frame.render_width, frame.render_height},
            .jitterOffset = {frame.jitter_x, frame.jitter_y},
            .motionVectorScale = {frame.mvs_x_scale, frame.mvs_y_scale},
            .frameTimeDelta = frame.frame_ms,
            .reset = frame.reset != 0,
            // Swapped for an inverted depth, as the super resolution does
            .cameraNear = (start.inverted_depth ? frame.far_plane : frame.near_plane),
            .cameraFar = (start.inverted_depth ? frame.near_plane : frame.far_plane),
            .cameraFovAngleVertical = frame.vert_fov,
            .viewSpaceToMetersFactor = frame.view_space_to_meters,
            .depth = read(DEPTH),
            .motionVectors = read(MOTION_VECTORS),
         };
         std::copy_n(frame.camera_right, 3, prepare.cameraRight);
         std::copy_n(frame.camera_up, 3, prepare.cameraUp);
         std::copy_n(frame.camera_forward, 3, prepare.cameraForward);
         std::copy_n(frame.camera_position, 3, prepare.cameraPosition);
         ffxDispatchDescFrameGeneration generate = {
            .header = {.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION},
            .commandList = list,
            .presentColor = read(FRAME),
            .numGeneratedFrames = 1, // It takes more, but leaves all after the first one black (3.1.6)
            .reset = frame.reset != 0,
            .backbufferTransferFunction = uint32_t(start.hdr ? (frame.scrgb ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ) : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB),
            .minMaxLuminance = {0.f, frame.max_nits},
            .generationRect = rect,
            .frameID = frame.n,
         };
         generate.outputs[0] = ffxApiGetResourceDX12(textures[GENERATED].Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
         const ffxReturnCode_t configured = configure(&context, &config.header);
         const ffxReturnCode_t prepared = (configured == FFX_API_RETURN_OK ? dispatch(&context, &prepare.header) : configured);
         const ffxReturnCode_t generated = (prepared == FFX_API_RETURN_OK ? dispatch(&context, &generate.header) : prepared);
         if (generated != FFX_API_RETURN_OK)
         {
            Print("FSR refused frame %llu (configure %u, prepare %u, generate %u)", (unsigned long long)frame.n, configured, prepared, generated);
         }
         return generated == FFX_API_RETURN_OK;
      }
   };

   struct Dlss
   {
      NVSDK_NGX_Parameter* parameters = nullptr;
      NVSDK_NGX_Handle* feature = nullptr;
      Start start;
      DirectX::XMFLOAT4X4 last_view = {}, last_projection = {};

      bool Create(Gpu* gpu, const Start& new_start, Reply* reply)
      {
         start = new_start;
         const std::filesystem::path directory = System::GetModulePath().parent_path() / L"Streamline"; // Not next to the exe, where the super resolution's NGX would load it too
         const wchar_t* const feature_paths[] = {directory.c_str()};
         NVSDK_NGX_FeatureCommonInfo info = {};
         info.PathListInfo.Path = feature_paths;
         info.PathListInfo.Length = 1;
         info.LoggingInfo.LoggingCallback = [](const char* text, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
         {
            printf("NGX: %s", text);
         };
#if DEVELOPMENT
         info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
#endif
         info.LoggingInfo.DisableOtherLoggingSinks = true;
         constexpr const char* PROJECT_ID = "d8238c51-1f2f-438d-a309-38c16e33c716"; // Luma's, see "DLSS.cpp"
         if (const NVSDK_NGX_Result result = NVSDK_NGX_D3D12_Init_with_ProjectID(PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", L".", gpu->device.Get(), &info); NVSDK_NGX_FAILED(result))
         {
            Print("NGX didn't start (0x%08X)", unsigned(result));
            return false;
         }
         if (const NVSDK_NGX_Result result = NVSDK_NGX_D3D12_GetCapabilityParameters(&parameters); NVSDK_NGX_FAILED(result))
         {
            Print("NGX has no capabilities (0x%08X)", unsigned(result));
            return false;
         }
         int available = 0;
         int init_result = 0;
         parameters->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &available);
         parameters->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &init_result);
         parameters->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &reply->max_generated);
         if (!available)
         {
            Print("DLSS frame generation isn't available (0x%08X): it needs an RTX 40 or newer, and hardware accelerated GPU scheduling on in Windows", unsigned(init_result));
            return false;
         }
         NVSDK_NGX_DLSSG_Create_Params desc = {
            .Width = start.width,
            .Height = start.height,
            .NativeBackbufferFormat = start.format,
            .RenderWidth = start.input_width,
            .RenderHeight = start.input_height,
            .DynamicResolutionScaling = true, // The game can draw into a part of the textures
         };
         const NVSDK_NGX_Result result = NGX_D3D12_CREATE_DLSSG(gpu->Open(), 1, 1, &feature, parameters, &desc);
         gpu->Execute();
         gpu->Wait(gpu->value);
         if (NVSDK_NGX_FAILED(result))
         {
            Print("DLSS refused to create the frame generation (0x%08X)", unsigned(result));
            return false;
         }
         return true;
      }

      bool Generate(ID3D12GraphicsCommandList* list, const Frame& frame, const SlotTextures& textures)
      {
         using namespace DirectX;
         const XMFLOAT4X4 view(frame.view);
         const XMFLOAT4X4 projection(frame.projection);
         if (frame.reset)
         {
            last_view = view;
            last_projection = projection;
         }
         const XMMATRIX view_to_clip = XMLoadFloat4x4(&projection);
         const XMMATRIX clip_to_view = XMMatrixInverse(nullptr, view_to_clip);
         const XMMATRIX view_to_last_view = XMMatrixInverse(nullptr, XMLoadFloat4x4(&view)) * XMLoadFloat4x4(&last_view);
         const XMMATRIX clip_to_last_clip = clip_to_view * view_to_last_view * XMLoadFloat4x4(&last_projection);
         last_view = view;
         last_projection = projection;

         NVSDK_NGX_DLSSG_Opt_Eval_Params options = {};
         const auto store = [](float (&target)[4][4], FXMMATRIX matrix)
         {
            XMFLOAT4X4 stored;
            XMStoreFloat4x4(&stored, matrix);
            std::memcpy(target, &stored, sizeof(target));
         };
         store(options.cameraViewToClip, view_to_clip);
         store(options.clipToCameraView, clip_to_view);
         store(options.clipToLensClip, XMMatrixIdentity());
         store(options.clipToPrevClip, clip_to_last_clip);
         store(options.prevClipToClip, XMMatrixInverse(nullptr, clip_to_last_clip));
         options.multiFrameCount = start.generated_frames;
         options.jitterOffset[0] = frame.jitter_x;
         options.jitterOffset[1] = frame.jitter_y;
         options.mvecScale[0] = frame.mvs_x_scale / float(frame.render_width);
         options.mvecScale[1] = frame.mvs_y_scale / float(frame.render_height);
         std::copy_n(frame.camera_right, 3, options.cameraRight);
         std::copy_n(frame.camera_up, 3, options.cameraUp);
         std::copy_n(frame.camera_forward, 3, options.cameraFwd);
         std::copy_n(frame.camera_position, 3, options.cameraPos);
         options.cameraNear = frame.near_plane;
         options.cameraFar = frame.far_plane;
         options.cameraFOV = frame.vert_fov;
         options.cameraAspectRatio = std::abs(frame.projection[5] / frame.projection[0]);
         options.colorBuffersHDR = start.hdr != 0;
         options.depthInverted = start.inverted_depth != 0;
         options.cameraMotionIncluded = true;
         options.motionVectorsInvalidValue = FLT_MAX; // Streamline's default, so all vectors are valid. The struct's 0 would drop the vectors of everything that stands still.
         options.reset = frame.reset != 0;
         options.mvecsSubrectSize = options.depthSubrectSize = {frame.render_width, frame.render_height};

         NVSDK_NGX_D3D12_DLSSG_Eval_Params resources = {
            .pBackbuffer = textures[FRAME].Get(),
            .pDepth = textures[DEPTH].Get(),
            .pMVecs = textures[MOTION_VECTORS].Get(),
            .pHudless = (frame.has_hudless ? textures[HUDLESS].Get() : nullptr),
         };
         NVSDK_NGX_Parameter_SetULL(parameters, NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frame.n);
         for (uint32_t i = 0; i < start.generated_frames; i++)
         {
            options.multiFrameIndex = i + 1;
            resources.pOutputInterpFrame = textures[GENERATED + i].Get();
            if (const NVSDK_NGX_Result result = NGX_D3D12_EVALUATE_DLSSG(list, feature, parameters, &resources, &options); NVSDK_NGX_FAILED(result))
            {
               Print("DLSS refused frame %llu, generated %u of %u (0x%08X)", (unsigned long long)frame.n, i + 1, start.generated_frames, unsigned(result));
               return false;
            }
         }
         return true;
      }
   };

   // An x64 ReShade the player put into "Streamline", for add-ons that change DLSS (e.g. to unlock more generated frames). It isn't next to the exe, as the game's own
   // 32-bit ReShade and its configuration are there. Call this before the device is created, as ReShade loads its add-ons then.
   inline void LoadReShade()
   {
      const std::filesystem::path directory = System::GetModulePath().parent_path() / L"Streamline";
      std::error_code error;
      if (!std::filesystem::exists(directory / L"ReShade64.dll", error))
      {
         return;
      }
      SetEnvironmentVariableW(L"RESHADE_BASE_PATH_OVERRIDE", directory.c_str());
      if (LoadLibraryW((directory / L"ReShade64.dll").c_str()))
      {
         Print("Loaded Streamline\\ReShade64.dll");
      }
      else
      {
         Print("Streamline\\ReShade64.dll didn't load (error %u)", unsigned(GetLastError()));
      }
   }

#if DEVELOPMENT
   // Writes everything of a few frames in a row, for a replay outside of the game: create the directory "Luma-FrameGeneration-dump" next to the exe while it generates. Each file is the
   // "Frame", then per texture its width, height, format and row pitch, and its rows.
   struct Dump
   {
      static constexpr uint32_t FRAMES = 6;

      std::filesystem::path directory;
      ComPtr<ID3D12Resource> buffers[FRAMES][TEXTURE_COUNT];
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[TEXTURE_COUNT] = {};
      Frame frames[FRAMES];
      uint32_t count = 0;
      bool active = false;

      void Record(const Gpu& gpu, const Frame& frame, const SlotTextures& textures, uint32_t used_textures)
      {
         if (directory.empty())
         {
            directory = System::GetModulePath().parent_path() / L"Luma-FrameGeneration-dump";
         }
         std::error_code error;
         active = active || (count == 0 && frame.n % 32 == 0 && std::filesystem::is_directory(directory, error));
         if (!active)
         {
            return;
         }
         frames[count] = frame;
         for (uint32_t i = 0; i < used_textures; i++)
         {
            const D3D12_RESOURCE_DESC desc = textures[i]->GetDesc();
            UINT64 size = 0;
            gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprints[i], nullptr, nullptr, &size);
            const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
            const D3D12_RESOURCE_DESC buffer_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {.Count = 1}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
            if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffers[count][i]))))
            {
               active = false;
               return;
            }
            const D3D12_TEXTURE_COPY_LOCATION source = {.pResource = textures[i].Get(), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            const D3D12_TEXTURE_COPY_LOCATION target = {.pResource = buffers[count][i].Get(), .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = footprints[i]};
            gpu.list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
         }
         count++;
      }

      // After the list was submitted
      void Write(const Gpu& gpu, uint32_t used_textures)
      {
         if (!active || count < FRAMES)
         {
            return;
         }
         active = false; // Once per process
         gpu.Wait(gpu.value);
         for (uint32_t n = 0; n < FRAMES; n++)
         {
            FILE* file = nullptr;
            if (_wfopen_s(&file, (directory / (std::to_wstring(n) + L".bin")).c_str(), L"wb") != 0)
            {
               return;
            }
            fwrite(&frames[n], sizeof(Frame), 1, file);
            for (uint32_t i = 0; i < used_textures; i++)
            {
               const D3D12_SUBRESOURCE_FOOTPRINT& footprint = footprints[i].Footprint;
               const uint32_t header[] = {footprint.Width, footprint.Height, uint32_t(footprint.Format), footprint.RowPitch};
               fwrite(header, sizeof(header), 1, file);
               void* data = nullptr;
               buffers[n][i]->Map(0, nullptr, &data);
               fwrite(data, footprint.RowPitch, footprint.Height, file);
               buffers[n][i].Reset();
            }
            fclose(file);
         }
         Print("Dumped %u frames", FRAMES);
      }
   };
#endif

   // Returns the process's exit code. The vendors' objects go with the process.
   inline int Run()
   {
      Start start;
      if (!Read(&start) || start.version != VERSION || start.generated_frames == 0 || start.generated_frames > MAX_GENERATED)
      {
         Print("Bad start message (version %u, expected %u)", start.version, VERSION);
         return 1;
      }
      auto* const reply = static_cast<Reply*>(MapViewOfFile(HANDLE(uintptr_t(start.reply)), FILE_MAP_WRITE, 0, 0, sizeof(Reply)));
      if (!reply)
      {
         Print("No reply mapping (error %u)", unsigned(GetLastError()));
         return 1;
      }
      const auto fail = [&]
      {
         reply->state.store(Reply::FAILED, std::memory_order_release);
         return 1;
      };

      if (start.dlss)
      {
         LoadReShade();
      }
      const LUID luid = {.LowPart = start.luid_low, .HighPart = start.luid_high};
      const ComPtr<IDXGIAdapter1> adapter = SRRunner::FindAdapter(luid);
      Gpu gpu;
      if (!adapter || !gpu.Init(adapter.Get()))
      {
         Print("No D3D12 device on the game's GPU");
         return fail();
      }
      SlotTextures textures[SLOTS];
      ComPtr<ID3D12Fence> fence_in, fence_out;
      const uint32_t used_textures = GENERATED + start.generated_frames;
      bool opened = SUCCEEDED(gpu.device->OpenSharedHandle(HANDLE(uintptr_t(start.fence_in)), IID_PPV_ARGS(&fence_in))) && SUCCEEDED(gpu.device->OpenSharedHandle(HANDLE(uintptr_t(start.fence_out)), IID_PPV_ARGS(&fence_out)));
      for (uint32_t slot = 0; slot < SLOTS; slot++)
      {
         for (uint32_t i = 0; i < used_textures; i++)
         {
            opened = opened && SUCCEEDED(gpu.device->OpenSharedHandle(HANDLE(uintptr_t(start.textures[slot][i])), IID_PPV_ARGS(&textures[slot][i])));
         }
      }
      if (!opened)
      {
         Print("The shared textures didn't open");
         return fail();
      }

      Fsr fsr;
      Dlss dlss;
      if (!(start.dlss ? dlss.Create(&gpu, start, reply) : fsr.Create(gpu.device.Get(), start, reply)))
      {
         return fail();
      }
      reply->state.store(Reply::READY, std::memory_order_release);
      Print("Ready: %s %s %ux%u, format %u, %s, %u generated per rendered frame (up to %u)", start.dlss ? "DLSS" : "FSR", reply->version_name, start.width, start.height, start.format, start.hdr ? "HDR" : "SDR", start.generated_frames, reply->max_generated);

#if DEVELOPMENT
      Dump dump;
#endif
      uint64_t frames = 0;
      for (Frame frame; Read(&frame); frames++)
      {
         const SlotTextures& slot = textures[frame.n % SLOTS];
         D3D12_RESOURCE_BARRIER barriers[TEXTURE_COUNT];
         for (uint32_t i = 0; i < used_textures; i++)
         {
            barriers[i] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
               .Transition = {.pResource = slot[i].Get(), .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, .StateBefore = D3D12_RESOURCE_STATE_COMMON, .StateAfter = (i < GENERATED ? READ_STATE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS)}};
         }
         gpu.queue->Wait(fence_in.Get(), frame.n);
         ID3D12GraphicsCommandList* const list = gpu.Open();
         list->ResourceBarrier(used_textures, barriers);
         const bool generated = (start.dlss ? dlss.Generate(list, frame, slot) : fsr.Generate(list, frame, slot));
         for (D3D12_RESOURCE_BARRIER& barrier : std::span(barriers, used_textures))
         {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
         }
         list->ResourceBarrier(used_textures, barriers);
#if DEVELOPMENT
         dump.Record(gpu, frame, slot, used_textures);
#endif
         gpu.Execute();
#if DEVELOPMENT
         dump.Write(gpu, used_textures);
#endif
         gpu.queue->Signal(fence_out.Get(), generated ? frame.n : UINT64_MAX);
         if (!generated)
         {
            gpu.Wait(gpu.value);
            return 1;
         }
      }
      gpu.Wait(gpu.value);
      Print("The game closed the pipe after %llu frames", (unsigned long long)frames);
      return 0;
   }
} // namespace FrameGenerationHelper
