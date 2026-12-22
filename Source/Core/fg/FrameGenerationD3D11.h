#pragma once

// Frame generation for D3D11 games. The generators only work on D3D12, so the game and ReShade get a swapchain that looks like a D3D11 one, while the D3D12 "Swapchain" below it
// shows the frames. The game draws into a texture both APIs share, and each present copies it on the D3D12 queue, between two shared fences.
#include "FrameGeneration.h"
#include "../includes/frame_pacer.h"

#include "../sr_bridge/SRBridgeD3D11.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <mutex>
#include <optional>
#include <utility>

namespace FrameGeneration
{
   class D3D11Swapchain final : public IDXGISwapChain4
   {
   public:
      // Null if it can't work here (the game then gets its plain swapchain). For "State::create_d3d11_swapchain".
      static Microsoft::WRL::ComPtr<IDXGISwapChain4> Create(IDXGIFactory2* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc, IDXGIOutput* output, CreateSwapChainForHwndFunction create_plain)
      {
         Microsoft::WRL::ComPtr<D3D11Swapchain> created;
         created.Attach(new D3D11Swapchain());
         Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediate_context;
         if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&created->device))))
         {
            created->device->GetImmediateContext(&immediate_context);
         }
         if (desc.SampleDesc.Count > 1 || !immediate_context || FAILED(immediate_context.As(&created->context)) || !created->CreateD3D12Objects())
         {
            Log(reshade::log::level::error, "This D3D11 swapchain can't be shown through D3D12, so frame generation is off");
            return nullptr;
         }

         created->game_desc = desc;
         DXGI_SWAP_CHAIN_DESC1 inner_desc = desc;
         inner_desc.Format = GetSharedFormat(desc.Format);
         inner_desc.BufferUsage |= DXGI_USAGE_RENDER_TARGET_OUTPUT;
         inner_desc.BufferCount = (std::max)(desc.BufferCount, MIN_BUFFER_COUNT);
         inner_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; // D3D12 has no others
         inner_desc.Flags &= ~DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE;
         created->inner = Swapchain::Create(factory, interop_queue, window, inner_desc, fullscreen_desc, output, create_plain);
         if (!created->inner || !created->CreateBuffers())
         {
            Log(reshade::log::level::error, "The D3D12 swapchain below the game's D3D11 one couldn't be created, so frame generation is off");
            return nullptr;
         }
         state.swapchain = created->inner.Get();
         current = created.Get();
         created->UpdateGpuPriority();
         return created;
      }

      // Copies this frame's depth and motion vectors, on the game's render thread, where they're ready. "desc" is what the generator gets, without the frame's id and the textures.
      // False if they can't be shared.
      bool SetSceneInputs(ID3D11DeviceContext* command_list, ID3D11Texture2D* depth_source, ID3D11Texture2D* motion_vectors_source, const PrepareDesc& desc)
      {
         if (!OpenInput(depth_source, true, &depth) || !OpenInput(motion_vectors_source, false, &motion_vectors))
         {
            return false;
         }
         if (depth_copier.depth_copy_uav)
         {
            depth_copier.CopyDepth(command_list, depth_source, desc.render_width, desc.render_height);
         }
         const D3D11_BOX render_area = {0, 0, 0, desc.render_width, desc.render_height, 1};
         if (!depth_copier.depth_copy_uav)
         {
            command_list->CopySubresourceRegion(depth.d3d11.Get(), 0, 0, 0, 0, depth_source, 0, &render_area);
         }
         command_list->CopySubresourceRegion(motion_vectors.d3d11.Get(), 0, 0, 0, 0, motion_vectors_source, 0, &render_area);
         scene = desc;
         return true;
      }

      // What the game draws this frame's image without the UI into: as it would show in the back buffer, same size and format. Asking for it counts as having drawn it.
      ID3D11Texture2D* GetHudless()
      {
         if (!hudless.d3d11 && !CreateShared(game_desc.Width, game_desc.Height, GetSharedFormat(game_desc.Format), D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, &hudless))
         {
            return nullptr;
         }
         has_hudless = true;
         return hudless.d3d11.Get();
      }

      // How to generate from the next present on, without the frame's id and the HUD-less texture. "low_latency": see "GetLatencyStartMs()", "boost" is for the generator's own Reflex.
      void SetPresentDesc(const PresentDesc& desc, bool low_latency, bool boost)
      {
         present_desc = desc;
         reduces_latency = low_latency;
         wanted_boost = boost;
      }

      // Why the last present didn't generate (a literal, for the UI), null if it did as asked
      const char* GetReason() const
      {
         return reason;
      }

      // Replaces the generator below the game's swapchain, which stays as it is, with what "State::make_generator" makes now. Only call it between two presents.
      // The caller then has to drop its views of "GetHudless()".
      HRESULT ReplaceGenerator()
      {
         DrainQueue(interop_queue);
         inner->ReplaceAtResize();
         // The game's own flags: the generators add theirs, and the game's next resize can't remove "ALLOW_TEARING"
         const HRESULT result = inner->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, game_desc.Flags & ~DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
         ReleaseInputs();
         if (SUCCEEDED(result))
         {
            // The new one starts with the defaults
            if (color_space)
            {
               inner->SetColorSpace1(*color_space);
            }
            if (hdr_metadata)
            {
               inner->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(*hdr_metadata), &*hdr_metadata);
            }
         }
         UpdateGpuPriority();
         return result;
      }

      bool CanReplace() const
      {
         return inner->CanReplace();
      }

      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override
      {
         if (!object)
         {
            return E_POINTER;
         }
         if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) || riid == __uuidof(IDXGISwapChain) || riid == __uuidof(IDXGISwapChain1) ||
             riid == __uuidof(IDXGISwapChain2) || riid == __uuidof(IDXGISwapChain3) || riid == __uuidof(IDXGISwapChain4))
         {
            AddRef();
            *object = static_cast<IDXGISwapChain4*>(this);
            return S_OK;
         }
         *object = nullptr;
         return E_NOINTERFACE;
      }
      ULONG STDMETHODCALLTYPE AddRef() override
      {
         return ++references;
      }
      ULONG STDMETHODCALLTYPE Release() override
      {
         const ULONG left = --references;
         if (left == 0)
         {
            delete this;
         }
         return left;
      }
      HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override
      {
         return inner->SetPrivateData(name, size, data);
      }
      HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* object) override
      {
         return inner->SetPrivateDataInterface(name, object);
      }
      HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override
      {
         return inner->GetPrivateData(name, size, data);
      }
      HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** parent) override
      {
         return inner->GetParent(riid, parent);
      }
      HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** out_device) override
      {
         return device->QueryInterface(riid, out_device);
      }

      // D3D11 games only ever draw into buffer 0
      HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID riid, void** surface) override
      {
         if (index >= game_desc.BufferCount || !back_buffer.d3d11)
         {
            return DXGI_ERROR_INVALID_CALL;
         }
         return back_buffer.d3d11->QueryInterface(riid, surface);
      }
      UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
      {
         return 0;
      }

      HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override
      {
         return PresentFrame(sync_interval, flags, nullptr);
      }
      HRESULT STDMETHODCALLTYPE Present1(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) override
      {
         return PresentFrame(sync_interval, flags, parameters);
      }

      HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override
      {
         {
            const std::lock_guard lock(state.mutex);
            if (state.generator)
            {
               state.generator->ReleaseFrameResources();
            }
         }
         DrainQueue(interop_queue);
         back_buffer = {};
         ReleaseInputs();
         const HRESULT result = inner->ResizeBuffers((count != 0 ? (std::max)(count, MIN_BUFFER_COUNT) : 0), width, height, GetSharedFormat(format), flags & ~DXGI_SWAP_CHAIN_FLAG_GDI_COMPATIBLE);
         if (SUCCEEDED(result))
         {
            game_desc.BufferCount = (count != 0 ? count : game_desc.BufferCount);
            game_desc.Format = (format != DXGI_FORMAT_UNKNOWN ? format : game_desc.Format);
            game_desc.Flags = flags;
         }
         // Also after a failure: the game still draws into the old size
         if (!CreateBuffers())
         {
            return E_FAIL;
         }
         return result;
      }
      HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* node_masks, IUnknown* const* queues) override
      {
         return ResizeBuffers(count, width, height, format, flags);
      }

      // As the game asked for it, not what is below
      HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* out_desc) override
      {
         const HRESULT result = inner->GetDesc(out_desc);
         if (SUCCEEDED(result))
         {
            out_desc->BufferDesc.Format = game_desc.Format;
            out_desc->BufferUsage = game_desc.BufferUsage;
            out_desc->BufferCount = game_desc.BufferCount;
            out_desc->SwapEffect = game_desc.SwapEffect;
            out_desc->Flags = game_desc.Flags;
         }
         return result;
      }
      HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* out_desc) override
      {
         if (!out_desc)
         {
            return DXGI_ERROR_INVALID_CALL;
         }
         *out_desc = game_desc;
         return S_OK;
      }

      HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE new_color_space) override
      {
         const HRESULT result = inner->SetColorSpace1(new_color_space);
         if (SUCCEEDED(result))
         {
            color_space = new_color_space;
         }
         return result;
      }
      HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata) override
      {
         if (type == DXGI_HDR_METADATA_TYPE_HDR10 && size == sizeof(DXGI_HDR_METADATA_HDR10) && metadata)
         {
            hdr_metadata = *static_cast<const DXGI_HDR_METADATA_HDR10*>(metadata);
         }
         else
         {
            hdr_metadata.reset();
         }
         return inner->SetHDRMetaData(type, size, metadata);
      }

      HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
      {
         return inner->GetFrameLatencyWaitableObject();
      }
      HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override
      {
         return inner->SetFullscreenState(fullscreen, target);
      }
      HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) override
      {
         return inner->GetFullscreenState(fullscreen, target);
      }
      HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* mode) override
      {
         return inner->ResizeTarget(mode);
      }
      HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** out_output) override
      {
         return inner->GetContainingOutput(out_output);
      }
      HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* statistics) override
      {
         return inner->GetFrameStatistics(statistics);
      }
      HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override
      {
         return inner->GetLastPresentCount(count);
      }
      HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* out_desc) override
      {
         return inner->GetFullscreenDesc(out_desc);
      }
      HRESULT STDMETHODCALLTYPE GetHwnd(HWND* out_window) override
      {
         return inner->GetHwnd(out_window);
      }
      HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void** core_window) override
      {
         return inner->GetCoreWindow(riid, core_window);
      }
      BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
      {
         return inner->IsTemporaryMonoSupported();
      }
      HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** out_output) override
      {
         return inner->GetRestrictToOutput(out_output);
      }
      HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* color) override
      {
         return inner->SetBackgroundColor(color);
      }
      HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* color) override
      {
         return inner->GetBackgroundColor(color);
      }
      HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override
      {
         return inner->SetRotation(rotation);
      }
      HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override
      {
         return inner->GetRotation(rotation);
      }
      HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override
      {
         return inner->SetSourceSize(width, height);
      }
      HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override
      {
         return inner->GetSourceSize(width, height);
      }
      HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override
      {
         return inner->SetMaximumFrameLatency(latency);
      }
      HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* latency) override
      {
         return inner->GetMaximumFrameLatency(latency);
      }
      HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix) override
      {
         return inner->SetMatrixTransform(matrix);
      }
      HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix) override
      {
         return inner->GetMatrixTransform(matrix);
      }
      HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE checked_color_space, UINT* support) override
      {
         return inner->CheckColorSpaceSupport(checked_color_space, support);
      }

      static inline D3D11Swapchain* current = nullptr; // Borrowed: ReShade's wrapper holds the reference

   private:
      static constexpr UINT MIN_BUFFER_COUNT = 3;
      static constexpr uint32_t FRAMES_IN_FLIGHT = 3; // D3D11's default, which its driver doesn't apply without D3D11 presents

      // One texture, seen by both devices
      struct SharedTexture
      {
         Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d11;
         Microsoft::WRL::ComPtr<ID3D12Resource> d3d12;
      };

      D3D11Swapchain() = default;
      ~D3D11Swapchain()
      {
         if (inner)
         {
            DrainQueue(interop_queue);
         }
         if (current == this)
         {
            current = nullptr;
         }
         if (event)
         {
            CloseHandle(event);
         }
      }

      // ponytail: plain textures can't have both a UNORM and an sRGB view, as swapchain buffers can. Luma upgrades the swapchain to formats without sRGB views.
      static DXGI_FORMAT GetSharedFormat(DXGI_FORMAT format)
      {
         switch (format)
         {
         case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
         case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
         default:
            return format;
         }
      }

      // Releases what the generator reads, as there may be none anymore. The queue has to be done with it. The next frame that generates makes it again.
      void ReleaseInputs()
      {
         hudless = {};
         std::fill(std::begin(hudless_copies), std::end(hudless_copies), nullptr);
         has_hudless = false;
         depth = {};
         motion_vectors = {};
         depth_copier.Reset(); // It holds a view of "depth"
         scene.reset();
      }

      // The game only leaves the GPU to others between its command lists: at a normal priority, every other shown frame came up to 3 ms late behind the game's next one
      void UpdateGpuPriority()
      {
         constexpr int LOWEST_PRIORITY = -7;
         const int priority = (state.generator ? LOWEST_PRIORITY : 0);
         Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
         if (priority != gpu_priority && SUCCEEDED(device.As(&dxgi_device)) && SUCCEEDED(dxgi_device->SetGPUThreadPriority(priority)))
         {
            gpu_priority = priority;
         }
      }

      bool CreateD3D12Objects()
      {
         if (!interop_queue && !CreateInteropQueue())
         {
            return false;
         }
         if (FAILED(interop_queue->GetDevice(IID_PPV_ARGS(&d3d12_device))) || FAILED(d3d12_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&frame_fence))))
         {
            return false;
         }
         for (Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& allocator : allocators)
         {
            if (FAILED(d3d12_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))))
            {
               return false;
            }
         }
         if (FAILED(d3d12_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))) || FAILED(list->Close()))
         {
            return false;
         }
         const D3D12_QUERY_HEAP_DESC query_heap_desc = {.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP, .Count = FRAMES_IN_FLIGHT};
         const D3D12_HEAP_PROPERTIES readback_heap = {.Type = D3D12_HEAP_TYPE_READBACK};
         const D3D12_RESOURCE_DESC readback_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = FRAMES_IN_FLIGHT * sizeof(uint64_t), .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {.Count = 1}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
         if (FAILED(d3d12_device->CreateQueryHeap(&query_heap_desc, IID_PPV_ARGS(&timestamps))) || FAILED(d3d12_device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &readback_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&timestamp_readback))) || FAILED(interop_queue->GetTimestampFrequency(&timestamp_frequency)))
         {
            return false;
         }
         for (int i = 0; i < 2; i++)
         {
            HANDLE handle = nullptr;
            if (FAILED(device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d3d11_fences[i]))) || FAILED(d3d11_fences[i]->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle)))
            {
               return false;
            }
            const HRESULT result = d3d12_device->OpenSharedHandle(handle, IID_PPV_ARGS(&d3d12_fences[i]));
            CloseHandle(handle);
            if (FAILED(result))
            {
               return false;
            }
         }
         return event != nullptr;
      }

      // On the game's adapter, natively (see "SRRunner::Gpu::Init()"). It stays for as long as the process lives, as Streamline only works with one device and queue.
      bool CreateInteropQueue()
      {
         Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
         Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
         if (FAILED(device.As(&dxgi_device)) || FAILED(dxgi_device->GetAdapter(&adapter)))
         {
            return false;
         }
         Microsoft::WRL::ComPtr<ID3D12DeviceFactory> device_factory;
         Microsoft::WRL::ComPtr<ID3D12Device> created;
         if (SUCCEEDED(D3D12GetInterface(CLSID_D3D12DeviceFactory, IID_PPV_ARGS(&device_factory))) && SUCCEEDED(device_factory->InitializeFromGlobalState()) && SUCCEEDED(device_factory->SetFlags(D3D12_DEVICE_FACTORY_FLAG_DISALLOW_STORING_NEW_DEVICE_AS_SINGLETON)))
         {
            device_factory->CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&created));
         }
         const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
         return (created || SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&created)))) && SUCCEEDED(created->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&interop_queue)));
      }

      bool CreateShared(UINT width, UINT height, DXGI_FORMAT format, UINT bind_flags, SharedTexture* texture)
      {
         const D3D11_TEXTURE2D_DESC desc = {
            .Width = width,
            .Height = height,
            .MipLevels = 1,
            .ArraySize = 1,
            .Format = format,
            .SampleDesc = {.Count = 1},
            .Usage = D3D11_USAGE_DEFAULT,
            .BindFlags = bind_flags,
            .MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE,
         };
         Microsoft::WRL::ComPtr<IDXGIResource1> resource;
         HANDLE handle = nullptr;
         SharedTexture created;
         if (FAILED(device->CreateTexture2D(&desc, nullptr, &created.d3d11)) || FAILED(created.d3d11.As(&resource)) || FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle)))
         {
            Log(reshade::log::level::error, "D3D11 couldn't share a %ux%u texture (format %u)", width, height, unsigned(format));
            return false;
         }
         const HRESULT result = d3d12_device->OpenSharedHandle(handle, IID_PPV_ARGS(&created.d3d12));
         CloseHandle(handle);
         if (FAILED(result))
         {
            Log(reshade::log::level::error, "D3D12 couldn't open a %ux%u texture (format %u, 0x%08X)", width, height, unsigned(format), unsigned(result));
            return false;
         }
         *texture = std::move(created);
         return true;
      }

      // The game's back buffer, at the inner swapchain's current size
      bool CreateBuffers()
      {
         DXGI_SWAP_CHAIN_DESC1 desc = {};
         if (FAILED(inner->GetDesc1(&desc)))
         {
            return false;
         }
         game_desc.Width = desc.Width;
         game_desc.Height = desc.Height;
         return CreateShared(desc.Width, desc.Height, GetSharedFormat(game_desc.Format), D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, &back_buffer);
      }

      // The shared copy of one of the game's textures, made again when it changes
      bool OpenInput(ID3D11Texture2D* source, bool is_depth, SharedTexture* input)
      {
         D3D11_TEXTURE2D_DESC desc = {};
         source->GetDesc(&desc);
         // Depth formats can't be shared, a shader copies them
         const DXGI_FORMAT depth_read_format = (is_depth ? SRBridge::Link::GetDepthReadFormat(desc.Format) : DXGI_FORMAT_UNKNOWN);
         const bool converts = depth_read_format != DXGI_FORMAT_UNKNOWN;
         const DXGI_FORMAT format = (converts ? DXGI_FORMAT_R32_FLOAT : desc.Format);
         if (input->d3d11)
         {
            D3D11_TEXTURE2D_DESC current_desc = {};
            input->d3d11->GetDesc(&current_desc);
            if (current_desc.Width == desc.Width && current_desc.Height == desc.Height && current_desc.Format == format && (!is_depth || depth_copier.depth_read_format == depth_read_format))
            {
               return true;
            }
            DrainQueue(interop_queue);
         }
         if (!CreateShared(desc.Width, desc.Height, format, D3D11_BIND_SHADER_RESOURCE | (converts ? D3D11_BIND_UNORDERED_ACCESS : 0), input))
         {
            return false;
         }
         if (!is_depth)
         {
            return true;
         }
         depth_copier.Reset();
         depth_copier.device = device;
         depth_copier.depth_read_format = depth_read_format;
         return !converts || depth_copier.CreateDepthCopy(input->d3d11.Get());
      }

      static void Transition(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
      {
         const D3D12_RESOURCE_BARRIER barrier = MakeTransition(resource, before, after);
         command_list->ResourceBarrier(1, &barrier);
      }

      // The generators read the HUD-less image after the present returned, when the game may already draw the next one, so they get a copy. FSR with async compute even reads it
      // during the next frame's copy: that alternates two.
      ID3D12Resource* CopyHudless()
      {
         Microsoft::WRL::ComPtr<ID3D12Resource>& copy = hudless_copies[present_desc.async_compute ? frame_id % std::size(hudless_copies) : 0];
         if (!copy)
         {
            const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC desc = hudless.d3d12->GetDesc();
            desc.Flags = D3D12_RESOURCE_FLAG_NONE;
            if (FAILED(d3d12_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&copy))))
            {
               return nullptr;
            }
         }
         Transition(list.Get(), copy.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
         list->CopyResource(copy.Get(), hudless.d3d12.Get());
         Transition(list.Get(), copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
         return copy.Get();
      }

      void WaitForFrame(uint64_t id)
      {
         if (frame_fence->GetCompletedValue() < id && SUCCEEDED(frame_fence->SetEventOnCompletion(id, event)))
         {
            WaitForSingleObject(event, INFINITE); // A removed device completes it too
         }
      }

      // Returns when the GPU finished the game's part of a frame, on the CPU's clock. The D3D12 list that starts with this timestamp waits for that part.
      double GetFrameEndMs(uint64_t id)
      {
         constexpr uint64_t CALIBRATION_INTERVAL = 64; // The clocks drift apart
         if (timestamp_calibration_ms == 0.0 || id % CALIBRATION_INTERVAL == 0)
         {
            uint64_t cpu_timestamp = 0;
            interop_queue->GetClockCalibration(&timestamp_calibration, &cpu_timestamp);
            timestamp_calibration_ms = FramePacer::TicksToMs(cpu_timestamp);
         }
         const SIZE_T offset = SIZE_T(id % FRAMES_IN_FLIGHT) * sizeof(uint64_t);
         const D3D12_RANGE read_range = {offset, offset + sizeof(uint64_t)};
         const D3D12_RANGE written_range = {};
         void* data = nullptr;
         if (FAILED(timestamp_readback->Map(0, &read_range, &data)))
         {
            return 0.0;
         }
         uint64_t timestamp = 0;
         std::memcpy(&timestamp, static_cast<const uint8_t*>(data) + offset, sizeof(timestamp));
         timestamp_readback->Unmap(0, &written_range);
         return timestamp_calibration_ms + double(int64_t(timestamp - timestamp_calibration)) * 1000.0 / double(timestamp_frequency);
      }

      // Returns when to let the game start its next frame, and so sample its input, for the lowest latency. 0 if it isn't known yet.
      // NVIDIA's Reflex can't do it here, as it sees neither D3D11 presents nor the game's work on the D3D12 queue (we measured 31 ms with or without it, 10 ms natively).
      double GetLatencyStartMs()
      {
         if (frame_id < 3)
         {
            return 0.0;
         }
         WaitForFrame(frame_id - 1);
         return pacer.GetNextStartMs(start_ms, present_ms, GetFrameEndMs(frame_id - 1));
      }

      HRESULT PresentFrame(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters)
      {
         if ((flags & DXGI_PRESENT_TEST) != 0)
         {
            return inner->Present(sync_interval, flags);
         }

         present_ms = FramePacer::GetTimeMs();
         const uint32_t slot = uint32_t(frame_id % FRAMES_IN_FLIGHT);
         ID3D12CommandAllocator* const allocator = allocators[slot].Get();
         WaitForFrame(frame_id - (std::min)(frame_id, uint64_t(FRAMES_IN_FLIGHT)));
         Microsoft::WRL::ComPtr<ID3D12Resource> inner_buffer;
         if (const HRESULT result = inner->GetBuffer(inner->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&inner_buffer)); FAILED(result) || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator, nullptr)))
         {
            return FAILED(result) ? result : DXGI_ERROR_DEVICE_REMOVED;
         }

         context->Signal(d3d11_fences[0].Get(), frame_id);
         context->Flush();
         interop_queue->Wait(d3d12_fences[0].Get(), frame_id);

         list->EndQuery(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot);
         list->ResolveQueryData(timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot, 1, timestamp_readback.Get(), slot * sizeof(uint64_t));
         // The shared textures are in COMMON outside this list, where copies can read them without a barrier
         Transition(list.Get(), inner_buffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
         list->CopyResource(inner_buffer.Get(), back_buffer.d3d12.Get());
         Transition(list.Get(), inner_buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
         inner_buffer.Reset(); // A resize fails while it's referenced

         Generator* generator = nullptr;
         {
            const std::lock_guard lock(state.mutex);
            generator = state.generator.get(); // It can only go between presents, on this thread
            PresentDesc desc = present_desc;
            desc.frame_id = frame_id;
            if (generator)
            {
               if (has_hudless && desc.generate)
               {
                  desc.hudless = CopyHudless();
               }
               has_hudless = false;
               if (scene && desc.generate)
               {
                  scene->frame_id = frame_id;
                  scene->depth = depth.d3d12.Get();
                  scene->motion_vectors = motion_vectors.d3d12.Get();
                  scene->inputs_last_until_present = false; // The game's next frame overwrites them
                  Transition(list.Get(), depth.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON, INPUT_READ_STATE);
                  Transition(list.Get(), motion_vectors.d3d12.Get(), D3D12_RESOURCE_STATE_COMMON, INPUT_READ_STATE);
                  generator->Prepare(list.Get(), *scene);
                  Transition(list.Get(), depth.d3d12.Get(), INPUT_READ_STATE, D3D12_RESOURCE_STATE_COMMON);
                  Transition(list.Get(), motion_vectors.d3d12.Get(), INPUT_READ_STATE, D3D12_RESOURCE_STATE_COMMON);
               }
            }
            scene.reset();
            list->Close();
            ID3D12CommandList* const lists[] = {list.Get()};
            interop_queue->ExecuteCommandLists(UINT(std::size(lists)), lists);
            // The game's next frame can draw into the shared textures once they were copied, without waiting for the generation
            interop_queue->Signal(d3d12_fences[1].Get(), frame_id);
            interop_queue->Signal(frame_fence.Get(), frame_id);
            context->Wait(d3d11_fences[1].Get(), frame_id);
            reason = state.failure;
            if (generator)
            {
               reason = generator->Configure(desc);
            }
         }

         HRESULT result = S_OK;
         if (parameters)
         {
            result = inner->Present1(sync_interval, flags, parameters);
         }
         else
         {
            result = inner->Present(sync_interval, flags);
         }
         if (generator)
         {
            generator->FinishPresent(wanted_boost); // It can sleep, so without the lock
         }
         if (reduces_latency)
         {
            FramePacer::SleepUntil(GetLatencyStartMs());
         }
         frame_id++;
         start_ms = FramePacer::GetTimeMs();
         return result;
      }

      static inline ID3D12CommandQueue* interop_queue = nullptr;

      std::atomic<ULONG> references = 1;
      Microsoft::WRL::ComPtr<ID3D11Device5> device;
      Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context; // The immediate one
      int gpu_priority = 0;                                 // Of the game's D3D11 device, as set here
      Microsoft::WRL::ComPtr<ID3D12Device> d3d12_device;
      Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocators[FRAMES_IN_FLIGHT];
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
      Microsoft::WRL::ComPtr<ID3D12Fence> frame_fence; // For the allocators
      HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      // Reach the frame's id once the game drew it, and once D3D12 copied it
      Microsoft::WRL::ComPtr<ID3D11Fence> d3d11_fences[2];
      Microsoft::WRL::ComPtr<ID3D12Fence> d3d12_fences[2];

      Microsoft::WRL::ComPtr<Swapchain> inner;
      DXGI_SWAP_CHAIN_DESC1 game_desc = {};
      std::optional<DXGI_COLOR_SPACE_TYPE> color_space;
      std::optional<DXGI_HDR_METADATA_HDR10> hdr_metadata;

      SharedTexture back_buffer, hudless, depth, motion_vectors;
      SRBridge::Link depth_copier; // Only its depth copy
      Microsoft::WRL::ComPtr<ID3D12Resource> hudless_copies[2];

      uint64_t frame_id = 1;
      std::optional<PrepareDesc> scene; // Of the frame being drawn
      bool has_hudless = false;
      PresentDesc present_desc;
      bool wanted_boost = false;
      const char* reason = nullptr;

      // For "GetLatencyStartMs()"
      bool reduces_latency = false;
      Microsoft::WRL::ComPtr<ID3D12QueryHeap> timestamps;
      Microsoft::WRL::ComPtr<ID3D12Resource> timestamp_readback;
      uint64_t timestamp_frequency = 1, timestamp_calibration = 0;
      double timestamp_calibration_ms = 0.0;
      FramePacer pacer;
      double start_ms = 0.0, present_ms = 0.0; // Of the current frame on the CPU
   };
} // namespace FrameGeneration
