#pragma once

// Frame generation on D3D12. For D3D11 games see "FrameGenerationD3D11.h", which puts this below their swapchain.
// The vendor's swapchain proxy replaces the DXGI swapchain below ReShade: we hook the DXGI factory's native creation functions, which ReShade's own hooks (or its factory proxy) call,
// and ReShade then wraps the proxy as it would the DXGI swapchain.
// So the game, Luma's composition and ReShade's effects all run once per rendered frame, and the proxy adds and paces the generated ones:
//   game -> ReShade's wrapper -> "Swapchain" -> the vendor's proxy (one "Generator") -> DXGI
// "Swapchain" stays for as long as the game's swapchain lives, what is below it can be replaced (also by the plain DXGI swapchain).
#include "../includes/frame_pacer.h"
#include "../includes/minhook.h"

#include <include/reshade.hpp>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

namespace FrameGeneration
{
   // The user's setting, saved by value (the UI has its own order)
   enum class Type : int
   {
      Off,
      FSR,
      DLSS,
      XeSS,
   };
#ifdef _WIN64
   constexpr Type LAST_TYPE = Type::XeSS;
#else
   constexpr Type LAST_TYPE = Type::DLSS; // XeSS isn't available there, see "BridgeGenerator"
#endif

   // To ReShade's log
   inline void Log(reshade::log::level level, const char* format, ...)
   {
      char text[512] = "[Frame Generation] ";
      const size_t prefix = strlen(text);
      va_list arguments;
      va_start(arguments, format);
      vsnprintf(text + prefix, sizeof(text) - prefix, format, arguments);
      va_end(arguments);
      reshade::log::message(level, text);
   }

   // For the generators' "GetUnavailableReason()", with paths relative to the game executable's folder
   inline bool HasFiles(const std::filesystem::path& directory, std::initializer_list<const wchar_t*> names)
   {
      return std::all_of(names.begin(), names.end(), [&directory](const wchar_t* name)
         {
            std::error_code error;
            return std::filesystem::exists(directory / name, error); });
   }

   // The 32-bit games' helper loads the same dlls, so this applies to it too
   inline const char* GetFsrUnavailableReason(const std::filesystem::path& directory)
   {
      return HasFiles(directory, {L"amd_fidelityfx_loader_dx12.dll", L"amd_fidelityfx_framegeneration_dx12.dll"}) ? nullptr : "Its amd_fidelityfx dlls are missing next to the game's executable";
   }

   constexpr uint32_t NVIDIA_VENDOR_ID = 0x10DE;

   inline D3D12_RESOURCE_BARRIER MakeTransition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
   {
      return {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {.pResource = resource, .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, .StateBefore = before, .StateAfter = after}};
   }

   constexpr D3D12_RESOURCE_STATES INPUT_READ_STATE = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

   // The scene inputs of a frame, the same ones its super resolution gets. They are only read while the game's list is recorded.
   struct PrepareDesc
   {
      uint64_t frame_id = 0; // Steps by one at each present
      bool reset = false;
      float frame_ms = 0.f;
      // Both in "INPUT_READ_STATE", and left there
      ID3D12Resource* depth = nullptr;
      ID3D12Resource* motion_vectors = nullptr;
      // Whether both stay unchanged and in that state until the next present, which saves DLSS a copy of them
      bool inputs_last_until_present = false;
      uint32_t render_width = 0, render_height = 0;
      float jitter_x = 0.f, jitter_y = 0.f;       // As "SR::SuperResolutionImpl::DrawData"
      float mvs_x_scale = 1.f, mvs_y_scale = 1.f; // To pixels, as "SR::SettingsData"
      bool mvs_jittered = false;
      bool inverted_depth = false;
      float near_plane = 0.f, far_plane = 0.f, vert_fov = 0.f;
      float view_space_to_meters = 1.f;         // As "SR::SuperResolutionImpl::DrawData"
      float view[16] = {}, projection[16] = {}; // Row-major, row vectors (clip = p * view * projection), without jitter
   };

   // The camera of "PrepareDesc::view" (row vectors: view = [R; t], so the world axes are R's columns)
   struct CameraVectors
   {
      float right[3] = {}, up[3] = {}, forward[3] = {}, position[3] = {};
   };
   inline CameraVectors GetCameraVectors(const PrepareDesc& desc)
   {
      const float* const view = desc.view;
      // The view's z axis points backwards with a right-handed projection (clip w = -z)
      const float forward_sign = (desc.projection[11] < 0.f ? -1.f : 1.f);
      CameraVectors camera;
      for (int i = 0; i < 3; i++)
      {
         camera.right[i] = view[i * 4 + 0];
         camera.up[i] = view[i * 4 + 1];
         camera.forward[i] = forward_sign * view[i * 4 + 2];
         camera.position[i] = -(view[i * 4 + 0] * view[12] + view[i * 4 + 1] * view[13] + view[i * 4 + 2] * view[14]);
      }
      return camera;
   }

   enum class ColorEncoding
   {
      SRGB,
      PQ,
      SCRGB,
   };

   // Describes the frame that is about to be presented
   struct PresentDesc
   {
      uint64_t frame_id = 0;
      bool generate = false;
      ID3D12Resource* hudless = nullptr; // The frame without the UI, in the swapchain's size, format and encoding, in COMMON. Optional.
      ColorEncoding encoding = ColorEncoding::SRGB;
      float max_nits = 0.f;
      uint32_t debug_flags = 0;   // The vendor's own debug drawing, 0 in Publishing
      bool async_compute = false; // FSR: generates on a compute queue, beside the next frame. "hudless" then has to stay unchanged during that frame.
      // Only for generators whose "GetLimits()" has more than the defaults, the others always double the frames
      uint32_t multiplier = 2;        // Frames shown per rendered one, "DYNAMIC_MULTIPLIER" to let the generator choose
      float dynamic_target_fps = 0.f; // Generated frames included, 0 for the display's refresh rate
      // Generated frames included, 0 for none. Below the target, "DYNAMIC_MULTIPLIER" would stay at the highest multiplier to reach it.
      float fps_limit = 0.f;

      // The shortest frame time "fps_limit" allows, 0 for none. Rounded down, so the limit is never below Dynamic's target.
      uint32_t GetFrameLimitUs() const
      {
         return fps_limit > 0.f ? uint32_t(1000000.f / fps_limit) : 0;
      }

      // The same for the rendered frames, for "FrameLimiter"
      double GetRenderedFrameLimitMs(uint32_t shown_per_rendered) const
      {
         return fps_limit > 0.f ? double(shown_per_rendered) * 1000.0 / double(fps_limit) : 0.0;
      }
   };

   constexpr uint32_t DYNAMIC_MULTIPLIER = 0;
   constexpr uint32_t MAX_MULTIPLIER = 6;

   // What this PC can do
   struct Limits
   {
      uint32_t max_multiplier = 2;
      bool dynamic = false;
      // The most the generator offers on any PC. The UI lists all of it and greys out what this PC can't do.
      uint32_t listed_multiplier = 2;
      bool lists_dynamic = false;

      // Returns the multiplier that runs when "multiplier" is selected
      uint32_t Clamp(uint32_t multiplier) const
      {
         if (multiplier == DYNAMIC_MULTIPLIER)
         {
            return dynamic ? DYNAMIC_MULTIPLIER : 2;
         }
         return (std::clamp)(multiplier, 2u, max_multiplier);
      }
   };

   // Counts the frames the proxy showed
   struct Stats
   {
      uint64_t real = 0;
      uint64_t generated = 0;
   };

   // All calls are serialized by the owner ("State::mutex"), the vendors' contexts aren't thread safe
   class Generator
   {
   public:
      virtual ~Generator() = default;

      // Creates the proxy (null if it can't, with the reason logged), once per generator. The caller owns the returned reference.
      virtual Microsoft::WRL::ComPtr<IDXGISwapChain4> CreateSwapchain(IDXGIFactory2* factory, ID3D12CommandQueue* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc) = 0;
      // Records the scene inputs, false if this frame can't generate. Leaves its own descriptor heaps, root signature and pipeline bound.
      virtual bool Prepare(ID3D12GraphicsCommandList* list, const PrepareDesc& desc) = 0;
      // At present, on every one: whether and how to generate from this frame. Null if it does as asked, else why it can't generate (a literal, for the UI).
      virtual const char* Configure(const PresentDesc& desc) = 0;
      // Right after each present, on the thread that presents and without "State::mutex" (it can sleep): for the FPS limit, and the latency if the generator owns it
      virtual void FinishPresent(bool boost)
      {
      }
      // For a generator that shows the frames on a thread of its own, behind a plain DXGI swapchain: the texture the next frame is copied into instead of the swapchain's buffer (same
      // size and format, in PRESENT), null in the others. Can wait until the oldest frame was shown.
      virtual ID3D12Resource* GetPresentTarget()
      {
         return nullptr;
      }
      // Hands the frame in "GetPresentTarget()" over, instead of the swapchain's present. Without "State::mutex", as it can sleep for the frame limit.
      virtual HRESULT PresentTarget(UINT sync_interval, UINT flags)
      {
         return E_NOTIMPL;
      }
      // Before the swapchain is resized: waits for the GPU and releases everything that references its buffers
      virtual void ReleaseFrameResources() = 0;
      // Before the swapchain's last release: also gives up the vendor's own references to it, or the window couldn't get another one. The destructor releases what has to outlive the swapchain.
      virtual void DestroySwapchain() = 0;
      Stats GetStats() const
      {
         return stats;
      }
      Limits GetLimits() const
      {
         return limits;
      }
      // The running version (e.g. "3.1.6"), empty while it isn't known
      const std::string& GetVersion() const
      {
         return version;
      }
      // Whether it brings its own latency reduction (Streamline's Reflex, XeLL), which Luma's Reflex then has to leave alone
      virtual bool OwnsLatency() const
      {
         return false;
      }
      // Why "CreateSwapchain()" failed (a literal, for the UI), null if it didn't
      const char* GetFailure() const
      {
         return failure;
      }

   protected:
      // Without the frame before there is nothing to interpolate from
      bool NeedsReset(const PrepareDesc& desc) const
      {
         return desc.reset || desc.frame_id != last_prepared_frame_id + 1;
      }

      const char* failure = nullptr;
      std::string version;
      Limits limits;
      Stats stats;
      uint64_t last_prepared_frame_id = UINT64_MAX - 1;
   };

   // Waits (bounded) for everything submitted to the queue so far
   inline void DrainQueue(ID3D12CommandQueue* queue)
   {
      Microsoft::WRL::ComPtr<ID3D12Device> device;
      Microsoft::WRL::ComPtr<ID3D12Fence> fence;
      if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || FAILED(queue->Signal(fence.Get(), 1)))
      {
         return;
      }
      const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (SUCCEEDED(fence->SetEventOnCompletion(1, event)))
      {
         WaitForSingleObject(event, 3000);
      }
      CloseHandle(event);
   }

   using CreateSwapChainFunction = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
   using CreateSwapChainForHwndFunction = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

   class Swapchain; // "State" points to it, and its methods use "state"

   struct State
   {
      std::recursive_mutex mutex; // Recursive: a vendor's creation can come back through the hooks
      // Makes the generator of the user's setting, null for none. Set before the hooks are installed.
      std::unique_ptr<Generator> (*make_generator)() = nullptr;
      // For D3D11 games: "D3D11Swapchain::Create()", which takes the device. Null in the others, whose D3D11 swapchains then stay plain. No D3D11 types here: they clash with Core's in D3D12 games.
      Microsoft::WRL::ComPtr<IDXGISwapChain4> (*create_d3d11_swapchain)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1&, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, CreateSwapChainForHwndFunction) = nullptr;
      std::unique_ptr<Generator> generator; // Of "swapchain", null while that is a plain DXGI one
      const char* failure = nullptr;        // Why "make_generator"'s last one couldn't start (a literal, for the UI), null if it did
      Swapchain* swapchain = nullptr;       // Borrowed: ReShade's wrapper holds the reference
      bool started_streamline = false;      // For as long as the process lives, see "KeepTimerResolution()"
   };
   inline State state;

   // Each frame. Some time after DLSS went, Streamline gives up the precise system timer for the whole process: a 1 ms sleep then took 15 ms, so XeSS showed its frames in pairs
   // at 64 rendered FPS, and the game's own sleeps are as long. A process has a single request, so one made before that would go with it.
   inline void KeepTimerResolution()
   {
      if (!state.started_streamline)
      {
         return;
      }
      using NtSetTimerResolution = LONG(NTAPI*)(ULONG resolution, BOOLEAN set, ULONG * current);
      static const auto set_timer_resolution = reinterpret_cast<NtSetTimerResolution>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetTimerResolution"));
      constexpr ULONG FINEST_RESOLUTION = 5000; // 0.5 ms, in 100 ns, so it can't replace a finer request
      ULONG current = 0;
      if (set_timer_resolution)
      {
         set_timer_resolution(FINEST_RESOLUTION, TRUE, &current);
      }
   }

   // What ReShade wraps instead of the vendor's proxy or the DXGI swapchain, one of which is below it. DXGI allows a window one swapchain, so another generator needs the last
   // one's destroyed first: "ResizeBuffers()" does both, as nothing holds the old buffers there.
   class Swapchain final : public IDXGISwapChain4
   {
   public:
      // Null if not even a plain one could be made
      static Microsoft::WRL::ComPtr<Swapchain> Create(IDXGIFactory2* factory, ID3D12CommandQueue* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc, IDXGIOutput* output, CreateSwapChainForHwndFunction create_plain)
      {
         Microsoft::WRL::ComPtr<Swapchain> created;
         created.Attach(new Swapchain());
         created->factory = factory;
         created->queue = queue;
         created->window = window;
         created->desc = desc;
         created->fullscreen_desc = (fullscreen_desc ? *fullscreen_desc : DXGI_SWAP_CHAIN_FULLSCREEN_DESC{.Windowed = TRUE});
         created->output = output;
         created->create_plain = create_plain;
         Microsoft::WRL::ComPtr<ID3D12Device> device;
         if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&created->private_data))) || FAILED(created->CreateInner()))
         {
            return nullptr;
         }
         return created;
      }

      // Has the next "ResizeBuffers()" replace what is below with what "State::make_generator" makes then. With the same buffer count, "GetCurrentBackBufferIndex()" goes on from where it was.
      void ReplaceAtResize()
      {
         replace_at_resize = true;
      }

      // Whether "ReplaceAtResize()" would work. A game that waits on the old swapchain's waitable object would never wake up again.
      bool CanReplace() const
      {
         BOOL is_fullscreen = FALSE;
         return !gave_waitable_object && SUCCEEDED(inner->GetFullscreenState(&is_fullscreen, nullptr)) && !is_fullscreen;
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
         return inner->QueryInterface(riid, object);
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

      // Kept over a replacement: ReShade finds its wrapper and the color space in it
      HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override
      {
         return private_data->SetPrivateData(name, size, data);
      }
      HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* object) override
      {
         return private_data->SetPrivateDataInterface(name, object);
      }
      HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override
      {
         return private_data->GetPrivateData(name, size, data);
      }

      HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID riid, void** surface) override
      {
         if (ID3D12Resource* const target = (state.generator ? state.generator->GetPresentTarget() : nullptr))
         {
            return target->QueryInterface(riid, surface);
         }
         return inner->GetBuffer(index < desc.BufferCount ? (index + desc.BufferCount - index_offset) % desc.BufferCount : index, riid, surface);
      }
      UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
      {
         return (inner->GetCurrentBackBufferIndex() + index_offset) % desc.BufferCount;
      }
      HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
      {
         gave_waitable_object = true;
         return inner->GetFrameLatencyWaitableObject();
      }
      // For Core, which gives it up before each resize, so it doesn't stand in the way of "CanReplace()"
      HANDLE GetLumaFrameLatencyWaitableObject()
      {
         return inner->GetFrameLatencyWaitableObject();
      }

      HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override
      {
         if (!std::exchange(replace_at_resize, false))
         {
            return OnResized(inner->ResizeBuffers(count, width, height, format, flags));
         }
         const std::lock_guard lock(state.mutex);
         const UINT next_index = GetCurrentBackBufferIndex();
         inner->GetDesc1(&desc); // For the zeros, which keep the current values
         desc.BufferCount = (count != 0 ? count : desc.BufferCount);
         desc.Width = (width != 0 ? width : desc.Width);
         desc.Height = (height != 0 ? height : desc.Height);
         desc.Format = (format != DXGI_FORMAT_UNKNOWN ? format : desc.Format);
         desc.Flags = flags;
         fullscreen_desc.Windowed = TRUE;
         const std::lock_guard inner_lock(inner_mutex);
         DestroyInner();
         const HRESULT result = CreateInner();
         if (SUCCEEDED(result))
         {
            index_offset = (next_index + desc.BufferCount - inner->GetCurrentBackBufferIndex()) % desc.BufferCount;
         }
         return result;
      }
      HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* node_masks, IUnknown* const* queues) override
      {
         return OnResized(inner->ResizeBuffers1(count, width, height, format, flags, node_masks, queues));
      }

      HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** parent) override
      {
         return inner->GetParent(riid, parent);
      }
      HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** device) override
      {
         return inner->GetDevice(riid, device);
      }
      HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override
      {
         KeepTimerResolution();
         if (state.generator && state.generator->GetPresentTarget() && (flags & DXGI_PRESENT_TEST) == 0)
         {
            return state.generator->PresentTarget(sync_interval, flags);
         }
         return inner->Present(sync_interval, flags);
      }
      HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override
      {
         return inner->SetFullscreenState(fullscreen, target);
      }
      HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) override
      {
         return inner->GetFullscreenState(fullscreen, target);
      }
      HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* out_desc) override
      {
         if (!out_desc)
         {
            return DXGI_ERROR_INVALID_CALL;
         }
         // ReShade asks for the window at every message, on whichever thread gets it. That can't wait for a replacement, which may itself wait for the window's thread.
         const std::shared_lock lock(inner_mutex, std::try_to_lock);
         if (lock)
         {
            return inner->GetDesc(out_desc);
         }
         *out_desc = {
            .BufferDesc = {.Width = desc.Width, .Height = desc.Height, .Format = desc.Format},
            .SampleDesc = desc.SampleDesc,
            .BufferUsage = desc.BufferUsage,
            .BufferCount = desc.BufferCount,
            .OutputWindow = window,
            .Windowed = fullscreen_desc.Windowed,
            .SwapEffect = desc.SwapEffect,
            .Flags = desc.Flags,
         };
         return S_OK;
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
      HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* out_desc) override
      {
         return inner->GetDesc1(out_desc);
      }
      HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* out_desc) override
      {
         return inner->GetFullscreenDesc(out_desc);
      }
      HRESULT STDMETHODCALLTYPE GetHwnd(HWND* out_window) override
      {
         if (!out_window)
         {
            return DXGI_ERROR_INVALID_CALL;
         }
         *out_window = window;
         return S_OK;
      }
      HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void** core_window) override
      {
         return inner->GetCoreWindow(riid, core_window);
      }
      HRESULT STDMETHODCALLTYPE Present1(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS* parameters) override
      {
         KeepTimerResolution();
         if (state.generator && state.generator->GetPresentTarget() && (flags & DXGI_PRESENT_TEST) == 0)
         {
            return state.generator->PresentTarget(sync_interval, flags); // Flip model swapchains ignore the dirty rectangles' contents: whole frames are shown
         }
         return inner->Present1(sync_interval, flags, parameters);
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
      HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE color_space, UINT* support) override
      {
         return inner->CheckColorSpaceSupport(color_space, support);
      }
      HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE color_space) override
      {
         return inner->SetColorSpace1(color_space);
      }
      HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata) override
      {
         return inner->SetHDRMetaData(type, size, metadata);
      }

   private:
      Swapchain() = default;
      ~Swapchain()
      {
         const std::lock_guard lock(state.mutex);
         if (inner)
         {
            DestroyInner();
         }
         if (state.swapchain == this)
         {
            state.swapchain = nullptr;
         }
      }

      HRESULT OnResized(HRESULT result)
      {
         if (SUCCEEDED(result))
         {
            inner->GetDesc1(&desc);
            index_offset = 0;
         }
         return result;
      }

      // This and "DestroyInner()" are called under "State::mutex"
      HRESULT CreateInner()
      {
         index_offset = 0;
         state.failure = nullptr;
         if (std::unique_ptr<Generator> generator = state.make_generator())
         {
            in_vendor_creation = true;
            inner = generator->CreateSwapchain(factory.Get(), queue.Get(), window, desc, &fullscreen_desc);
            in_vendor_creation = false;
            if (inner)
            {
               state.generator = std::move(generator);
               return S_OK;
            }
            state.failure = generator->GetFailure();
         }
         // The window can still be taken for a moment by the last one. ponytail: without a swapchain at the end, the game is lost.
         HRESULT result = E_FAIL;
         constexpr int ATTEMPTS = 20;
         for (int attempt = 0; attempt < ATTEMPTS; attempt++)
         {
            Microsoft::WRL::ComPtr<IDXGISwapChain1> plain;
            result = create_plain(factory.Get(), queue.Get(), window, &desc, &fullscreen_desc, output.Get(), &plain);
            if (SUCCEEDED(result))
            {
               result = plain.As(&inner);
            }
            if (result != E_ACCESSDENIED)
            {
               break;
            }
            Sleep(50);
         }
         if (FAILED(result))
         {
            Log(reshade::log::level::error, "DXGI couldn't create the swapchain (0x%08X)", unsigned(result));
         }
         return result;
      }

      void DestroyInner()
      {
         if (state.generator)
         {
            state.generator->DestroySwapchain();
         }
         else
         {
            DrainQueue(queue.Get());
         }
         inner.Reset();
         state.generator.reset();
      }

   public:
      // The vendor's proxy creates its own DXGI swapchain through the hooked functions
      static inline thread_local bool in_vendor_creation = false;

   private:
      std::atomic<ULONG> references = 1;
      Microsoft::WRL::ComPtr<IDXGISwapChain4> inner;
      std::shared_mutex inner_mutex;                    // Held while "inner" is replaced. Only for the calls that come from any thread, the others are the presenting thread's.
      Microsoft::WRL::ComPtr<ID3D12Fence> private_data; // Only for its private data store, which works as DXGI's
      UINT index_offset = 0;                            // From the inner buffer indices to the ones given out
      bool replace_at_resize = false;
      bool gave_waitable_object = false;

      // What "CreateInner()" needs to create the inner swapchain again
      Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
      Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
      Microsoft::WRL::ComPtr<IDXGIOutput> output;
      HWND window = nullptr;
      DXGI_SWAP_CHAIN_DESC1 desc = {};
      DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_desc = {};
      CreateSwapChainForHwndFunction create_plain = nullptr; // Below the hooks
   };

   // The hooks of the native creation functions, below ReShade's
   namespace SwapchainHook
   {
      constexpr size_t CREATE_SWAP_CHAIN_VTABLE_INDEX = 10;
      constexpr size_t CREATE_SWAP_CHAIN_FOR_HWND_VTABLE_INDEX = 15;

      inline MinHook::HookedFunction<CreateSwapChainFunction> create_swapchain;
      inline MinHook::HookedFunction<CreateSwapChainForHwndFunction> create_swapchain_for_hwnd;

      // Null if there's nothing to wrap: the game then gets its plain swapchain
      inline Microsoft::WRL::ComPtr<IDXGISwapChain4> Create(IDXGIFactory* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc, IDXGIOutput* output)
      {
         Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
         Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
         if (!window || !device || FAILED(factory->QueryInterface(IID_PPV_ARGS(&factory2))) || (FAILED(device->QueryInterface(IID_PPV_ARGS(&queue))) && !state.create_d3d11_swapchain))
         {
            return nullptr;
         }
         const std::lock_guard lock(state.mutex);
         // One swapchain: an overlay's or a launcher's second one stays plain
         if (state.swapchain)
         {
            return nullptr;
         }
         if (!queue)
         {
            return state.create_d3d11_swapchain(factory2.Get(), device, window, desc, fullscreen_desc, output, create_swapchain_for_hwnd.original);
         }
         Microsoft::WRL::ComPtr<Swapchain> swapchain = Swapchain::Create(factory2.Get(), queue.Get(), window, desc, fullscreen_desc, output, create_swapchain_for_hwnd.original);
         state.swapchain = swapchain.Get();
         return swapchain;
      }

      inline HRESULT STDMETHODCALLTYPE CreateSwapChainDetour(IDXGIFactory* factory, IUnknown* device, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapchain)
      {
         if (!Swapchain::in_vendor_creation && desc && swapchain)
         {
            const DXGI_SWAP_CHAIN_DESC1 desc1 = {
               .Width = desc->BufferDesc.Width,
               .Height = desc->BufferDesc.Height,
               .Format = desc->BufferDesc.Format,
               .SampleDesc = desc->SampleDesc,
               .BufferUsage = desc->BufferUsage,
               .BufferCount = desc->BufferCount,
               .Scaling = DXGI_SCALING_STRETCH,
               .SwapEffect = desc->SwapEffect,
               .AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED,
               .Flags = desc->Flags,
            };
            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_desc = {
               .RefreshRate = desc->BufferDesc.RefreshRate,
               .ScanlineOrdering = desc->BufferDesc.ScanlineOrdering,
               .Scaling = desc->BufferDesc.Scaling,
               .Windowed = desc->Windowed,
            };
            if (Microsoft::WRL::ComPtr<IDXGISwapChain4> created = Create(factory, device, desc->OutputWindow, desc1, &fullscreen_desc, nullptr))
            {
               *swapchain = created.Detach();
               return S_OK;
            }
         }
         return create_swapchain.original(factory, device, desc, swapchain);
      }

      inline HRESULT STDMETHODCALLTYPE CreateSwapChainForHwndDetour(IDXGIFactory2* factory, IUnknown* device, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc, IDXGIOutput* output, IDXGISwapChain1** swapchain)
      {
         if (!Swapchain::in_vendor_creation && desc && swapchain)
         {
            if (Microsoft::WRL::ComPtr<IDXGISwapChain4> created = Create(factory, device, window, *desc, fullscreen_desc, output))
            {
               *swapchain = created.Detach();
               return S_OK;
            }
         }
         return create_swapchain_for_hwnd.original(factory, device, window, desc, fullscreen_desc, output, swapchain);
      }

      // Reads the file of the loaded module that holds "address". Empty if it can't be read.
      inline std::vector<uint8_t> ReadModuleFile(const void* address, HMODULE* module)
      {
         wchar_t path[MAX_PATH] = {};
         if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), module) || GetModuleFileNameW(*module, path, MAX_PATH) == 0)
         {
            return {};
         }
         // Not "LoadLibraryExW(LOAD_LIBRARY_AS_DATAFILE)": for a loaded module it returns that module, with the replaced slots and laid out by section
         std::error_code error;
         const uintmax_t size = std::filesystem::file_size(path, error);
         if (error)
         {
            return {};
         }
         std::vector<uint8_t> file(static_cast<size_t>(size));
         std::ifstream stream(path, std::ios::binary);
         if (!stream.read(reinterpret_cast<char*>(file.data()), std::streamsize(file.size())))
         {
            return {};
         }
         return file;
      }

      // A vtable slot as the file of its module (dxgi.dll) has it: ReShade and overlays replace the slots in memory, their hooks end up calling this function
      inline void* ReadOriginalSlot(const std::vector<uint8_t>& file, HMODULE module, void** vtable, size_t index)
      {
         const uint8_t* const file_base = file.data();
         const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(file_base + reinterpret_cast<const IMAGE_DOS_HEADER*>(file_base)->e_lfanew);
         const auto module_base = reinterpret_cast<uintptr_t>(module);
         const auto slot_rva = DWORD(reinterpret_cast<uintptr_t>(vtable + index) - module_base);
         void* function = nullptr;
         const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(headers);
         for (WORD i = 0; i < headers->FileHeader.NumberOfSections; i++, section++)
         {
            if (slot_rva >= section->VirtualAddress && slot_rva + sizeof(uintptr_t) <= section->VirtualAddress + section->SizeOfRawData)
            {
               uintptr_t file_address = 0; // Relative to the file's preferred base
               std::memcpy(&file_address, file_base + section->PointerToRawData + (slot_rva - section->VirtualAddress), sizeof(file_address));
               const uintptr_t function_rva = file_address - headers->OptionalHeader.ImageBase;
               if (function_rva < headers->OptionalHeader.SizeOfImage)
               {
                  function = reinterpret_cast<void*>(module_base + function_rva);
               }
               break;
            }
         }
         return function;
      }

      // Before the game creates its swapchain, not under the loader lock (it creates a factory)
      inline bool Install()
      {
         if (create_swapchain.target && create_swapchain_for_hwnd.target)
         {
            return true;
         }
         Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
         if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
         {
            Log(reshade::log::level::error, "No DXGI factory, so frame generation is off");
            return false;
         }
         // ReShade's factory proxy (when it uses one instead of vtable hooks) gives out the native factory under this
         constexpr GUID RESHADE_UNWRAPPED_GUID = {0x7f2c9a11, 0x3b4e, 0x4d6a, {0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42}}; // {7F2C9A11-3B4E-4D6A-812F-5E9CD37A1B42}
         Microsoft::WRL::ComPtr<IDXGIFactory> native_factory;
         if (FAILED(factory->QueryInterface(RESHADE_UNWRAPPED_GUID, reinterpret_cast<void**>(native_factory.GetAddressOf()))))
         {
            native_factory = factory;
         }
         void** const vtable = *reinterpret_cast<void***>(native_factory.Get());
         HMODULE module = nullptr;
         const std::vector<uint8_t> file = ReadModuleFile(vtable, &module);
         void* const create_swapchain_target = (file.empty() ? nullptr : ReadOriginalSlot(file, module, vtable, CREATE_SWAP_CHAIN_VTABLE_INDEX));
         void* const create_swapchain_for_hwnd_target = (file.empty() ? nullptr : ReadOriginalSlot(file, module, vtable, CREATE_SWAP_CHAIN_FOR_HWND_VTABLE_INDEX));
         if (!create_swapchain_target || !create_swapchain_for_hwnd_target ||
             !MinHook::Attach(&create_swapchain, create_swapchain_target, &CreateSwapChainDetour) || !MinHook::Attach(&create_swapchain_for_hwnd, create_swapchain_for_hwnd_target, &CreateSwapChainForHwndDetour))
         {
            MinHook::Detach(&create_swapchain);
            Log(reshade::log::level::error, "Couldn't hook the DXGI swapchain creation, so frame generation is off");
            return false;
         }
         return true;
      }

      // False if another module hooked over one of them, which then stays (see "MinHook::Detach()")
      inline bool Uninstall()
      {
         bool removed_all = MinHook::Detach(&create_swapchain_for_hwnd);
         removed_all &= MinHook::Detach(&create_swapchain);
         return removed_all;
      }
   } // namespace SwapchainHook
} // namespace FrameGeneration
