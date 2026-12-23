#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE

#include "Effects/FrameGeneration/D3D12/D3D12BridgeFG.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dxgi1_6.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include "Effects/FrameGeneration/D3D12/FGBridgeProtocol.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace BridgeFG {
namespace {
namespace Wrappers = Microsoft::WRL::Wrappers;
using Handle = Wrappers::HandleT<Wrappers::HandleTraits::HANDLETraits>;
using LowLatency::GetTimeMs;
using LowLatency::SleepUntil;

constexpr UINT MIN_BUFFER_COUNT = 4;
constexpr DWORD MAX_WAIT_MS = 5000; // For the game's GPU: longer than Windows lets it hang, and a removed device ends every wait
constexpr DWORD MAX_HELPER_WAIT_MS = 1000; // For a generated frame

bool HasFile(const std::filesystem::path& path)
{
   std::error_code error;
   return std::filesystem::is_regular_file(path, error);
}

bool HasRuntime(Type type)
{
   if (type == Type::DlssG)
      return HasFile(System::Paths::GetRuntimeDirectory(L"Streamline", L"nvngx_dlssg.dll", L"Streamline") / L"nvngx_dlssg.dll");
   constexpr std::wstring_view FSR_DLL = L"amd_fidelityfx_framegeneration_dx12.dll";
   return type == Type::FsrFg && HasFile(System::Paths::GetRuntimeDirectory(L"FidelityFXFG", FSR_DLL, L"FidelityFXFG") / FSR_DLL);
}

// Both go back to the states they were in (`target` to COMMON)
void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* target, ID3D12Resource* source, D3D12_RESOURCE_STATES source_state)
{
   D3D12_RESOURCE_BARRIER barriers[] = {
      {.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST}},
      {.Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE}},
   };
   list->ResourceBarrier(UINT(std::size(barriers)), barriers);
   list->CopyResource(target, source);
   for (D3D12_RESOURCE_BARRIER& barrier : barriers)
      std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
   list->ResourceBarrier(UINT(std::size(barriers)), barriers);
}

bool CreateSharedTexture(ID3D12Device* device, uint64_t width, uint32_t height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, ComPtr<ID3D12Resource>& texture)
{
   const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
   const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {.Count = 1}, .Flags = flags};
   const HRESULT result = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(texture.ReleaseAndGetAddressOf()));
   if (FAILED(result))
      Log::Error("FG bridge: D3D12 refused a shared {}x{} texture (format {}, 0x{:08X})", width, height, int(format), uint32_t(result));
   return SUCCEEDED(result);
}

// False once the fence can't reach it: the time is over, or `process` ended
bool WaitForFence(ID3D12Fence* fence, uint64_t value, HANDLE event, HANDLE process = nullptr)
{
   const DWORD max_wait_ms = process ? MAX_HELPER_WAIT_MS : MAX_WAIT_MS;
   if (fence->GetCompletedValue() >= value)
      return true;
   if (FAILED(fence->SetEventOnCompletion(value, event)))
      return false;
   const HANDLE handles[] = {event, process};
   const ULONGLONG start = GetTickCount64();
   // The event can also be of an earlier wait that ended without it
   for (ULONGLONG waited = 0; waited < max_wait_ms; waited = GetTickCount64() - start)
   {
      const DWORD result = WaitForMultipleObjects(process ? 2 : 1, handles, FALSE, DWORD(max_wait_ms - waited));
      if (fence->GetCompletedValue() >= value)
         return true;
      if (result != WAIT_OBJECT_0)
         return false;
   }
   return false;
}

using FrameTextures = ComPtr<ID3D12Resource>[Bridge::SLOTS][Bridge::DEPTH]; // The frame and its HUD-less image

// What the helper's generator and its textures are made for
struct HelperInputs
{
   uint64_t depth_width = 0, motion_vectors_width = 0;
   uint32_t depth_height = 0, motion_vectors_height = 0;
   DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN, motion_vectors_format = DXGI_FORMAT_UNKNOWN;
   bool hdr = false, inverted_depth = false;
   uint32_t generated_frames = 1;

   bool operator==(const HelperInputs&) const = default;
};

// The helper's process with everything it shares, for one HelperInputs. The frames it generates for hold it too.
struct Helper
{
   HelperInputs inputs;
   Type type = Type::FsrFg;
   Handle process, job, mapping, frames;
   Bridge::Message* message = nullptr;
   std::vector<Handle> shared; // The helper opens them from this process
   ComPtr<ID3D12Resource> textures[Bridge::SLOTS][Bridge::TEXTURE_COUNT]; // From DEPTH on
   // Shared, so Windows sets them to UINT64_MAX when the helper dies: what this process releases or reads never relies on them
   ComPtr<ID3D12Fence> fence_in, fence_out;
   bool ready = false;
   std::atomic<bool> stuck = false; // Set by the watcher: it runs, without an answer

   ~Helper()
   {
      if (process.IsValid())
      {
         message->stop = 1;
         ReleaseSemaphore(frames.Get(), 1, nullptr);
         if (WaitForSingleObject(process.Get(), 500) == WAIT_TIMEOUT)
            TerminateProcess(process.Get(), ERROR_TIMEOUT);
      }
      if (message)
         UnmapViewOfFile(message);
   }

   bool IsRunning() const { return WaitForSingleObject(process.Get(), 0) == WAIT_TIMEOUT; }

   uint64_t Share(ID3D12Device* device, ID3D12DeviceChild* object)
   {
      Handle handle;
      if (!object || FAILED(device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, handle.GetAddressOf())))
         return 0;
      return uintptr_t(shared.emplace_back(std::move(handle)).Get());
   }

   // Null when it started, else what failed. It's ready at a later Poll, as its SDKs take a while to load.
   const char* Start(ID3D12Device* device, const FrameTextures& frame_textures, const DXGI_SWAP_CHAIN_DESC1& desc)
   {
      mapping.Attach(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Bridge::Message), nullptr));
      frames.Attach(CreateSemaphoreW(nullptr, 0, LONG_MAX, nullptr));
      if (mapping.IsValid())
         message = static_cast<Bridge::Message*>(MapViewOfFile(mapping.Get(), FILE_MAP_WRITE, 0, 0, sizeof(Bridge::Message)));
      if (!message || !frames.IsValid())
         return "Windows refused its shared memory";
      const LUID luid = device->GetAdapterLuid();
      message->version = Bridge::VERSION;
      message->type = type;
      message->luid_low = luid.LowPart;
      message->luid_high = luid.HighPart;
      message->width = desc.Width;
      message->height = desc.Height;
      message->format = desc.Format;
      message->input_width = uint32_t(inputs.depth_width);
      message->input_height = inputs.depth_height;
      message->hdr = inputs.hdr;
      message->inverted_depth = inputs.inverted_depth;
      message->generated_frames = inputs.generated_frames;
      message->frames = uintptr_t(frames.Get());

      const uint32_t used_textures = Bridge::GENERATED + inputs.generated_frames;
      bool created = SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_in))) && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_out)));
      for (uint32_t slot = 0; slot < Bridge::SLOTS; slot++)
      {
         created = created && CreateSharedTexture(device, inputs.depth_width, inputs.depth_height, inputs.depth_format, D3D12_RESOURCE_FLAG_NONE, textures[slot][Bridge::DEPTH]) &&
            CreateSharedTexture(device, inputs.motion_vectors_width, inputs.motion_vectors_height, inputs.motion_vectors_format, D3D12_RESOURCE_FLAG_NONE, textures[slot][Bridge::MOTION_VECTORS]);
         for (uint32_t i = Bridge::GENERATED; i < used_textures; i++)
            created = created && CreateSharedTexture(device, desc.Width, desc.Height, desc.Format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, textures[slot][i]);
         for (uint32_t i = 0; i < used_textures && created; i++)
         {
            message->textures[slot][i] = Share(device, i < Bridge::DEPTH ? frame_textures[slot][i].Get() : textures[slot][i].Get());
            created = message->textures[slot][i] != 0;
         }
      }
      message->fence_in = Share(device, fence_in.Get());
      message->fence_out = Share(device, fence_out.Get());
      if (!created || !message->fence_in || !message->fence_out)
         return "the graphics driver refused its shared textures";

      const std::filesystem::path path = System::Modules::GetSelfDirectory() / Bridge::HELPER_NAME;
      std::wstring arguments = std::format(L"\"{}\" {} {} {}", path.native(), Bridge::HELPER_ARGUMENT, GetCurrentProcessId(), uintptr_t(mapping.Get()));
      STARTUPINFOW startup = {.cb = sizeof(STARTUPINFOW)};
      PROCESS_INFORMATION info = {};
      if (!CreateProcessW(path.c_str(), arguments.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, path.parent_path().c_str(), &startup, &info))
      {
         Log::Warning("FG bridge: can't start Luma-Upscaler.exe (error {})", GetLastError());
         return "Luma-Upscaler.exe couldn't start";
      }
      process.Attach(info.hProcess);
      // Goes with the game, even when it crashes
      job.Attach(CreateJobObjectW(nullptr, nullptr));
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
      limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      if (!job.IsValid() || !SetInformationJobObject(job.Get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)) || !AssignProcessToJobObject(job.Get(), process.Get()))
         Log::Warning("FG bridge: no job object for Luma-Upscaler.exe (error {})", GetLastError());
      ResumeThread(info.hThread);
      CloseHandle(info.hThread);
      return nullptr;
   }
};

struct SubmittedFrame
{
   uint64_t n = 0;
   uint32_t generated = 0;
   UINT sync_interval = 0, flags = 0;
   std::shared_ptr<Helper> helper; // Null without generated frames
   double done_ms = 0.0; // When its generated frames were done, or the frame itself without any
};
} // namespace

// Three threads: the game's one hands its frames over, a watcher takes the time each one was done at, and a presenter shows them.
class Output
{
public:
   ~Output() { Destroy(); }

   HRESULT Create(const SwapchainRequest& request)
   {
      queue = request.queue;
      window = request.window;
      // A queue of its own, or the shown frames would wait behind the game's next one
      const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT, .Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH};
      HRESULT result = queue->GetDevice(IID_PPV_ARGS(&device));
      if (SUCCEEDED(result))
         result = device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&present_queue));
      if (SUCCEEDED(result))
         result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&present_fence));
      if (SUCCEEDED(result))
         result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&drawn_fence));
      for (ComPtr<ID3D12CommandAllocator>& allocator : present_allocators)
         if (SUCCEEDED(result))
            result = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
      if (SUCCEEDED(result))
         result = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, present_allocators[0].Get(), nullptr, IID_PPV_ARGS(&present_list));
      if (SUCCEEDED(result))
         result = present_list->Close();
      watcher_event.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      present_event.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      if (FAILED(result) || !watcher_event.IsValid() || !present_event.IsValid())
         return FAILED(result) ? result : E_OUTOFMEMORY;
      present_queue->SetName(L"Luma frame generation present queue");

      DXGI_SWAP_CHAIN_DESC1 desc = *request.desc;
      desc.BufferCount = std::max(desc.BufferCount, MIN_BUFFER_COUNT);
      ComPtr<IDXGISwapChain1> created;
      result = request.factory->CreateSwapChainForHwnd(present_queue.Get(), window, &desc, request.fullscreen_desc, nullptr, &created);
      if (SUCCEEDED(result))
         result = created.As(&swapchain);
      if (FAILED(result))
         return result;
      watcher = std::thread(&Output::Watch, this);
      presenter = std::thread(&Output::Show, this);
      return S_OK;
   }

   // With the release of its swapchain
   void Destroy()
   {
      if (!swapchain)
         return;
      StopHelper();
      {
         const std::scoped_lock lock(mutex);
         quits = true;
      }
      changed.notify_all();
      watcher.join();
      presenter.join();
      DrainPresentQueue();
      swapchain.Reset();
   }

   IDXGISwapChain4* GetSwapchain() const { return swapchain.Get(); }

   // The slot of the frame being drawn, once the frame it held was shown
   UINT GetSlot()
   {
      std::unique_lock lock(mutex);
      changed.wait_for(lock, std::chrono::milliseconds(MAX_WAIT_MS), [this] { return shown + Bridge::SLOTS > next_frame; });
      return UINT(next_frame % Bridge::SLOTS);
   }

   ID3D12Resource* GetFrame(UINT slot)
   {
      if (slot >= Bridge::SLOTS || (!frame_textures[0][Bridge::FRAME] && !CreateFrameTextures()))
         return nullptr;
      return frame_textures[slot][Bridge::FRAME].Get();
   }

   // The rest of TagFrame, once there's something to generate from
   bool TagFrame(State& state, const Config& config, const FrameInputs& inputs)
   {
      debug_view = config.debug_view;
      tagged.reset();
      if (!config.generate)
      {
         if (!ShouldGenerate())
         {
            StopHelper();
            failed = false; // Turning it on again is another try
         }
         return false;
      }
      if (failed || !inputs.command_list || !frame_textures[0][Bridge::FRAME] || GetForegroundWindow() != GetAncestor(window, GA_ROOT))
         return false;
      if (helper && !Poll(state))
         return false;

      const D3D12_RESOURCE_DESC depth = inputs.depth->GetDesc();
      const D3D12_RESOURCE_DESC motion_vectors = inputs.motion_vectors->GetDesc();
      const HelperInputs wanted = {
         .depth_width = depth.Width,
         .motion_vectors_width = motion_vectors.Width,
         .depth_height = depth.Height,
         .motion_vectors_height = motion_vectors.Height,
         .depth_format = depth.Format,
         .motion_vectors_format = motion_vectors.Format,
         .hdr = inputs.hdr,
         .inverted_depth = inputs.constants.inverted_depth,
         .generated_frames = std::min(ClampGeneratedFrames(config.generated_frames, state.capabilities), Bridge::MAX_GENERATED),
      };
      if (!helper || helper->inputs != wanted)
      {
         StopHelper();
         auto started = std::make_shared<Helper>();
         started->inputs = wanted;
         started->type = state.type;
         if (const char* const failure = started->Start(device.Get(), frame_textures, frame_desc))
            Fail(failure);
         else
         {
            helper = std::move(started);
            Log::Info("FG bridge: started the helper for {}, {}x{}, {} generated per rendered frame", GetTypeName(state.type), frame_desc.Width, frame_desc.Height, wanted.generated_frames);
         }
         return false;
      }
      if (!helper->ready)
         return false;

      const uint32_t slot = uint32_t(next_frame % Bridge::SLOTS);
      Copy(inputs.command_list, helper->textures[slot][Bridge::DEPTH].Get(), inputs.depth, inputs.states.depth);
      Copy(inputs.command_list, helper->textures[slot][Bridge::MOTION_VECTORS].Get(), inputs.motion_vectors, inputs.states.motion_vectors);
      bool has_hudless = false;
      if (inputs.hudless)
      {
         const D3D12_RESOURCE_DESC hudless = inputs.hudless->GetDesc();
         has_hudless = hudless.Width == frame_desc.Width && hudless.Height == frame_desc.Height && hudless.Format == frame_desc.Format;
         if (has_hudless)
            Copy(inputs.command_list, frame_textures[slot][Bridge::HUDLESS].Get(), inputs.hudless, inputs.states.hudless);
      }
      // The slot's last frame was shown: the helper is done with its message
      Bridge::FrameMessage& frame = helper->message->slots[slot];
      frame = {.n = next_frame, .has_hudless = has_hudless, .max_nits = max_nits, .debug_view = debug_view, .constants = inputs.constants};
      frame.constants.reset |= last_generated_frame + 1 != next_frame;
      tagged = helper;
      return true;
   }

   HRESULT Present(UINT sync_interval, UINT flags)
   {
      if (flags & DXGI_PRESENT_TEST)
         return swapchain->Present(sync_interval, flags);
      SubmittedFrame frame = {.n = next_frame, .sync_interval = sync_interval, .flags = flags, .helper = std::move(tagged)};
      tagged.reset();
      queue->Signal(drawn_fence.Get(), frame.n);
      if (frame.helper)
      {
         queue->Signal(frame.helper->fence_in.Get(), frame.n);
         frame.generated = frame.helper->inputs.generated_frames;
         last_generated_frame = frame.n;
         ReleaseSemaphore(frame.helper->frames.Get(), 1, nullptr);
      }
      presented_frames = 1 + frame.generated;
      {
         const std::scoped_lock lock(mutex);
         next_frame++;
         submitted_frames.push_back(std::move(frame));
      }
      changed.notify_all();
      return present_result;
   }

   uint32_t GetPresentedFrames() const { return presented_frames; }

   void Suspend()
   {
      StopHelper();
      failed = false; // The next frames try again
   }

   template <typename Call>
   HRESULT CallDrained(Call&& call)
   {
      WaitUntilShown();
      return call();
   }

   HRESULT Resize(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
   {
      StopHelper();
      WaitUntilShown();
      DrainPresentQueue();
      for (auto& slot : frame_textures)
         for (ComPtr<ID3D12Resource>& texture : slot)
            texture.Reset();
      return swapchain->ResizeBuffers(count ? std::max(count, MIN_BUFFER_COUNT) : 0, width, height, format, flags);
   }

   HRESULT SetHdrMetadata(DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata)
   {
      max_nits = type == DXGI_HDR_METADATA_TYPE_HDR10 && size == sizeof(DXGI_HDR_METADATA_HDR10) ? float(static_cast<const DXGI_HDR_METADATA_HDR10*>(metadata)->MaxMasteringLuminance) : 0.f;
      return CallDrained([&] { return swapchain->SetHDRMetaData(type, size, metadata); });
   }

private:
   static constexpr uint32_t PRESENT_LISTS = 8;

   // In the swapchain's current size and format
   bool CreateFrameTextures()
   {
      Hooks::Scope::Guard scope;
      if (FAILED(swapchain->GetDesc1(&frame_desc)))
         return false;
      for (auto& slot : frame_textures)
         for (ComPtr<ID3D12Resource>& texture : slot)
            if (!CreateSharedTexture(device.Get(), frame_desc.Width, frame_desc.Height, frame_desc.Format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, texture))
            {
               frame_textures[0][Bridge::FRAME].Reset();
               return false;
            }
      return true;
   }

   // Frames stay without generated ones until the user, a resize or a restart tries again
   void Fail(const std::string& reason)
   {
      StopHelper();
      failed = true;
      Notifications::Post(Notifications::Kind::Warning, std::format("Frame generation is off: {}", reason));
   }

   // False if the helper can't be used in this frame
   bool Poll(State& state)
   {
      if (helper->ready)
      {
         if (helper->IsRunning() && !helper->stuck)
            return true;
         Fail(helper->stuck ? "its helper doesn't answer, see Luma-FrameGeneration.log next to the game's executable" : "its helper stopped, see Luma-FrameGeneration.log next to the game's executable");
         return false;
      }
      const Bridge::HelperState reply = helper->message->state.load(std::memory_order_acquire);
      if (reply == Bridge::HelperState::Ready)
      {
         helper->ready = true;
         const char* const name = helper->message->version_name;
         state.capabilities.version = std::string(name, strnlen(name, sizeof(helper->message->version_name)));
         state.capabilities.max_generated_frames = std::clamp(helper->message->max_generated, 1u, Bridge::MAX_GENERATED);
         Log::Info("FG bridge: the helper is ready ({}), up to {}x", state.capabilities.version, state.capabilities.max_generated_frames + 1);
         return true;
      }
      if (reply == Bridge::HelperState::WrongVersion)
      {
         Fail(std::format("Luma-Upscaler.exe is of another Luma version (protocol {}, this one needs {}), install both from the same archive", helper->message->helper_version, Bridge::VERSION));
         return false;
      }
      if (reply == Bridge::HelperState::Starting && helper->IsRunning())
         return false;
      if (reply == Bridge::HelperState::Starting && helper->message->helper_version == 0)
      {
         DWORD code = 0;
         GetExitCodeProcess(helper->process.Get(), &code);
         Fail(std::format("Luma-Upscaler.exe has no frame generation or stopped at once (exit code {}), install it from the same archive as Luma's dll", code));
         return false;
      }
      if (state.type == Type::DlssG && GetProvider() == Provider::Auto && HasRuntime(Type::FsrFg))
      {
         Log::Info("FG bridge: DLSS-G could not start, using FSR FG (see Luma-FrameGeneration.log)");
         StopHelper();
         state.type = Type::FsrFg;
         state.capabilities = {};
         return false;
      }
      Fail(std::format("{} refused to start, see Luma-FrameGeneration.log next to the game's executable", GetTypeName(state.type)));
      return false;
   }

   void StopHelper()
   {
      tagged.reset();
      if (!helper)
         return;
      // The frames handed over can still need its textures
      WaitUntilShown();
      helper.reset();
   }

   void WaitUntilShown()
   {
      std::unique_lock lock(mutex);
      changed.wait_for(lock, std::chrono::milliseconds(MAX_WAIT_MS), [this] { return shown + 1 >= next_frame; });
   }

   // Between frames, or after the presenter ended
   void DrainPresentQueue()
   {
      if (SUCCEEDED(present_queue->Signal(present_fence.Get(), present_value + 1)))
         WaitForFence(present_fence.Get(), ++present_value, present_event.Get());
   }

   // The next of `frames`, false once the output goes
   bool Take(std::deque<SubmittedFrame>& frames, SubmittedFrame& frame)
   {
      std::unique_lock lock(mutex);
      changed.wait(lock, [&] { return quits || !frames.empty(); });
      if (frames.empty())
         return false;
      frame = std::move(frames.front());
      frames.pop_front();
      return true;
   }

   // The watcher's thread. The presenter can't take the times itself: its own delays would end up in the pace it follows.
   void Watch()
   {
      Hooks::Scope::Guard scope;
      SetThreadDescription(GetCurrentThread(), L"Luma FG watcher");
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
      SubmittedFrame frame;
      while (Take(submitted_frames, frame))
      {
         if (frame.generated > 0)
         {
            Helper& generator = *frame.helper;
            if (generator.stuck || !WaitForFence(generator.fence_out.Get(), frame.n, watcher_event.Get(), generator.process.Get()))
            {
               frame.generated = 0;
               generator.stuck = generator.IsRunning();
            }
            else if (generator.fence_out->GetCompletedValue() == UINT64_MAX)
               frame.generated = 0; // It died or gave up
         }
         WaitForFence(drawn_fence.Get(), frame.n, watcher_event.Get());
         frame.done_ms = GetTimeMs();
         {
            const std::scoped_lock lock(mutex);
            done_frames.push_back(std::move(frame));
         }
         frame = {};
         changed.notify_all();
      }
   }

   // Copies into the current buffer, the only one D3D12 allows writing to, and only on the swapchain's queue. This is long before it's
   // shown, so the present has no GPU work to wait for.
   void CopyToSwapchain(ID3D12Resource* source)
   {
      ID3D12CommandAllocator* const allocator = present_allocators[present_value % PRESENT_LISTS].Get();
      WaitForFence(present_fence.Get(), present_value + 1 - std::min(present_value + 1, uint64_t(PRESENT_LISTS)), present_event.Get());
      ComPtr<ID3D12Resource> buffer;
      if (FAILED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))) || FAILED(allocator->Reset()) || FAILED(present_list->Reset(allocator, nullptr)))
         return;
      Copy(present_list.Get(), buffer.Get(), source, D3D12_RESOURCE_STATE_COMMON); // The buffer's PRESENT is COMMON
      present_list->Close();
      ID3D12CommandList* const lists[] = {present_list.Get()};
      present_queue->ExecuteCommandLists(1, lists);
      present_queue->Signal(present_fence.Get(), ++present_value);
   }

   void ShowBuffer(const SubmittedFrame& frame)
   {
      const bool tears = frame.sync_interval == 0 && (frame_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0; // Also what VRR needs in a window
      const UINT flags = frame.flags & ~UINT(DXGI_PRESENT_ALLOW_TEARING | DXGI_PRESENT_DO_NOT_WAIT);
      present_result = swapchain->Present(frame.sync_interval, flags | (tears ? DXGI_PRESENT_ALLOW_TEARING : 0u));
   }

   // The presenter's thread
   void Show()
   {
      Hooks::Scope::Guard scope;
      SetThreadDescription(GetCurrentThread(), L"Luma FG presenter");
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
      constexpr double MAX_FRAME_MS = 100.0; // Longer ones are loading or a pause, not a pace to follow
      constexpr double SMOOTHING = 0.1;
      constexpr double CATCH_UP = 0.8; // Of the pace, for late frames. Shown at once instead, they'd come in pairs.
      constexpr double MARGIN = 0.05; // Of a rendered frame, for the jitter of both clocks
      // Of a rendered frame. DLSS holds the GPU for about 2 ms without a break, right when one of many frames is due: this moves them off it.
      constexpr double MULTI_FRAME_PHASE = 0.15;
      double average_ms = 0.0, copy_ms = 0.0; // Of a rendered frame, and of the copy to the swapchain
      double last_done_ms = 0.0, last_shown_ms = 0.0;
      SubmittedFrame frame;
      while (Take(done_frames, frame))
      {
         const double frame_ms = frame.done_ms - last_done_ms;
         last_done_ms = frame.done_ms;
         if (frame_ms > MAX_FRAME_MS)
         {
            average_ms = 0.0;
            last_shown_ms = 0.0;
         }
         else
            average_ms = average_ms > 0.0 ? std::lerp(average_ms, frame_ms, SMOOTHING) : frame_ms;
         const uint32_t slot = uint32_t(frame.n % Bridge::SLOTS);
         const uint32_t generated = average_ms > 0.0 ? frame.generated : 0;
         ID3D12Resource* rendered = frame_textures[slot][Bridge::FRAME].Get();
         if (generated > 0 && debug_view == DebugView::GeneratedOnly)
            rendered = frame.helper->textures[slot][Bridge::GENERATED + generated - 1].Get();
         const double copy_start_ms = GetTimeMs();
         CopyToSwapchain(generated > 0 ? frame.helper->textures[slot][Bridge::GENERATED].Get() : rendered);
         WaitForFence(present_fence.Get(), present_value, present_event.Get());
         const double last_copy_ms = GetTimeMs() - copy_start_ms;
         copy_ms = copy_ms > 0.0 ? std::lerp(copy_ms, last_copy_ms, SMOOTHING) : last_copy_ms;
         if (generated > 0)
         {
            const double step_ms = average_ms / (1 + generated);
            const double earliest_ms = frame.done_ms + copy_ms + average_ms * (MARGIN + (generated > 1 ? MULTI_FRAME_PHASE : 0.0));
            // A little faster than the pace, or a delay would stay for good
            const double cadence_ms = last_shown_ms > 0.0 ? last_shown_ms + step_ms - average_ms * 0.02 : earliest_ms;
            double target_ms = std::max(std::clamp(cadence_ms, earliest_ms, earliest_ms + step_ms * 0.75), last_shown_ms + step_ms * CATCH_UP);
            for (uint32_t i = 1; i <= generated; i++)
            {
               SleepUntil(target_ms);
               ShowBuffer(frame);
               CopyToSwapchain(i < generated ? frame.helper->textures[slot][Bridge::GENERATED + i].Get() : rendered);
               const bool is_behind = [this] {
                  const std::scoped_lock lock(mutex);
                  return !done_frames.empty();
               }();
               target_ms += step_ms * (is_behind ? CATCH_UP : 1.0);
            }
            SleepUntil(target_ms);
            last_shown_ms = target_ms;
         }
         else
            last_shown_ms = 0.0;
         ShowBuffer(frame);
         WaitForFence(present_fence.Get(), present_value, present_event.Get()); // The game draws into the slot again
         const uint64_t n = frame.n;
         frame = {};
         {
            const std::scoped_lock lock(mutex);
            shown = n;
         }
         changed.notify_all();
      }
   }

   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue; // The one the game's frames are copied on
   HWND window = nullptr;
   ComPtr<IDXGISwapChain4> swapchain; // DXGI's
   DXGI_SWAP_CHAIN_DESC1 frame_desc = {}; // Of `frame_textures`
   FrameTextures frame_textures;
   ComPtr<ID3D12Fence> drawn_fence; // Reaches the frame's number once it's drawn

   // The game's thread
   std::shared_ptr<Helper> helper;
   std::shared_ptr<Helper> tagged; // Set once the frame being drawn has its inputs
   uint64_t last_generated_frame = 0;
   uint32_t presented_frames = 1;
   float max_nits = 0.f;
   bool failed = false;
   std::atomic<DebugView> debug_view = DebugView::Off;

   std::mutex mutex; // Of the next ones
   std::condition_variable changed;
   uint64_t next_frame = 1; // The one being drawn, written by the game's thread only
   std::deque<SubmittedFrame> submitted_frames; // For the watcher
   std::deque<SubmittedFrame> done_frames; // For the presenter
   uint64_t shown = 0;
   bool quits = false;

   std::thread watcher, presenter;
   Handle watcher_event;

   // The presenter's thread
   ComPtr<ID3D12CommandQueue> present_queue;
   ComPtr<ID3D12Fence> present_fence;
   ComPtr<ID3D12CommandAllocator> present_allocators[PRESENT_LISTS];
   ComPtr<ID3D12GraphicsCommandList> present_list;
   uint64_t present_value = 0;
   Handle present_event;
   std::atomic<HRESULT> present_result = S_OK; // Of the last one, which the game gets from its next
};

namespace {
// What the D3D11 proxy presents on: its buffers are the frames' shared textures, the rest is DXGI's swapchain
class Swapchain final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                           Microsoft::WRL::ChainInterfaces<IDXGISwapChain4, IDXGISwapChain3, IDXGISwapChain2, IDXGISwapChain1, IDXGISwapChain, IDXGIDeviceSubObject, IDXGIObject>>
{
public:
   explicit Swapchain(std::shared_ptr<Output> output) : output(std::move(output)), real(this->output->GetSwapchain()) {}

   ~Swapchain() override
   {
      real.Reset();
      output->Destroy();
   }

   HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override { return output->Present(sync_interval, flags); }

   HRESULT STDMETHODCALLTYPE Present1(UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS*) override { return output->Present(sync_interval, flags); }

   UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return output->GetSlot(); }

   HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID riid, void** surface) override
   {
      ID3D12Resource* const frame = output->GetFrame(index);
      return frame ? frame->QueryInterface(riid, surface) : DXGI_ERROR_INVALID_CALL;
   }

   HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override { return output->Resize(count, width, height, format, flags); }

   HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*) override { return E_NOTIMPL; }

   HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* metadata) override { return output->SetHdrMetadata(type, size, metadata); }

   // Not between a frame's presents
   HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE color_space) override
   {
      return output->CallDrained([&] { return real->SetColorSpace1(color_space); });
   }

   HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput* target) override
   {
      return output->CallDrained([&] { return real->SetFullscreenState(fullscreen, target); });
   }

   HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* mode) override { return real->ResizeTarget(mode); }

   HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void* data) override { return real->SetPrivateData(name, size, data); }

   HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID name, const IUnknown* object) override { return real->SetPrivateDataInterface(name, object); }

   HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT* size, void* data) override { return real->GetPrivateData(name, size, data); }

   HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** parent) override { return real->GetParent(riid, parent); }

   HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** device) override { return real->GetDevice(riid, device); }

   HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fullscreen, IDXGIOutput** target) override { return real->GetFullscreenState(fullscreen, target); }

   HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* desc) override { return real->GetDesc(desc); }

   HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** target) override { return real->GetContainingOutput(target); }

   HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* statistics) override { return real->GetFrameStatistics(statistics); }

   HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override { return real->GetLastPresentCount(count); }

   HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override { return real->GetDesc1(desc); }

   HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) override { return real->GetFullscreenDesc(desc); }

   HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override { return real->GetHwnd(window); }

   HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID riid, void** window) override { return real->GetCoreWindow(riid, window); }

   BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return real->IsTemporaryMonoSupported(); }

   HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** target) override { return real->GetRestrictToOutput(target); }

   HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* color) override { return real->SetBackgroundColor(color); }

   HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* color) override { return real->GetBackgroundColor(color); }

   HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override { return real->SetRotation(rotation); }

   HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* rotation) override { return real->GetRotation(rotation); }

   HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override { return real->SetSourceSize(width, height); }

   HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override { return real->GetSourceSize(width, height); }

   HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override { return real->SetMaximumFrameLatency(latency); }

   HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* latency) override { return real->GetMaximumFrameLatency(latency); }

   HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return real->GetFrameLatencyWaitableObject(); }

   HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* matrix) override { return real->SetMatrixTransform(matrix); }

   HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* matrix) override { return real->GetMatrixTransform(matrix); }

   HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE color_space, UINT* support) override { return real->CheckColorSpaceSupport(color_space, support); }

private:
   std::shared_ptr<Output> output;
   ComPtr<IDXGISwapChain4> real;
};
} // namespace

std::optional<Capabilities> Load(State& state, ID3D12Device*)
{
   // The fences and textures shared with the helper aren't reliable there
   if (System::Modules::IsWine())
   {
      Log::Info("FG bridge: frame generation needs Windows in a 32-bit game");
      return std::nullopt;
   }
   if (!HasFile(System::Modules::GetSelfDirectory() / Bridge::HELPER_NAME) || !HasRuntime(state.type))
   {
      Log::Warning("FG bridge: Luma-Upscaler.exe or the files of {} are missing", GetTypeName(state.type));
      return std::nullopt;
   }
   state.capabilities = {.max_generated_frames = state.type == Type::DlssG ? Bridge::MAX_GENERATED : 1u, .version = "in Luma-Upscaler.exe"};
   return state.capabilities;
}

std::expected<ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(State& state, const SwapchainRequest& request)
{
   if (!request.via_d3d11_proxy)
      return std::unexpected(E_NOTIMPL);
   auto output = std::make_shared<Output>();
   if (const HRESULT result = output->Create(request); FAILED(result))
      return std::unexpected(result);
   state.output = output;
   return ComPtr<IDXGISwapChain1>(Microsoft::WRL::Make<Swapchain>(std::move(output)));
}

bool TagFrame(State& state, const Config& config, const FrameInputs& inputs)
{
   return state.output && state.output->TagFrame(state, config, inputs);
}

bool Suspend(State& state)
{
   if (state.output)
      state.output->Suspend();
   return true;
}

uint32_t GetPresentedFrames(const State& state)
{
   return state.output ? state.output->GetPresentedFrames() : 1;
}
} // namespace BridgeFG
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
#endif
