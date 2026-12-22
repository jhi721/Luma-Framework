#pragma once

// Frame generation for 32-bit games: FSR and DLSS are x64 only, so the x64 helper computes the generated frames into shared textures (see "FrameGenerationBridgeProtocol.h"), and this shows
// and paces them in the game's process. A swapchain of the helper's on the game's window worked too, but G-SYNC didn't follow it.
// There are three threads: the game's one hands its frames over, a watcher takes the time each one was done at, and a presenter shows them.
#include "FrameGeneration.h"
#include "FrameGenerationBridgeProtocol.h"
#include "../includes/frame_pacer.h"
#include "../sr_bridge/SRBridgeProtocol.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>

#pragma comment(lib, "dxguid.lib") // CLSID_D3D12DeviceFactory in "FrameGenerationD3D11.h"

namespace FrameGeneration
{
   namespace Bridge = FrameGenerationBridge;
   static_assert(MAX_MULTIPLIER - 1 <= Bridge::MAX_GENERATED);

   class BridgeGenerator final : public Generator
   {
   public:
      // Null if this PC may run it, else why not (a literal, for the UI)
      static const char* GetUnavailableReason(const std::filesystem::path& directory, Type type, uint32_t vendor_id)
      {
         if (type == Type::XeSS)
         {
            return "Not available in 32-bit games";
         }
         // The fences and textures shared with the helper aren't reliable on Wine, and any available type already puts the D3D12 swapchain below the game's, even with the setting off
         if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version"))
         {
            return "Not available in 32-bit games on Linux";
         }
         if (!HasFiles(directory, {SRBridgeProtocol::kHelperName}))
         {
            return "Luma-Upscaler.exe is missing next to the game's executable";
         }
         if (type == Type::FSR)
         {
            return GetFsrUnavailableReason(directory);
         }
         if (vendor_id != 0 && vendor_id != NVIDIA_VENDOR_ID)
         {
            return "Needs an NVIDIA GPU";
         }
         return HasFiles(directory, {L"Streamline/nvngx_dlssg.dll"}) ? nullptr : "nvngx_dlssg.dll is missing in the \"Streamline\" folder next to the game's executable";
      }

      explicit BridgeGenerator(Type type) : type(type)
      {
         limits.listed_multiplier = (type == Type::DLSS ? MAX_MULTIPLIER : 2);
      }
      ~BridgeGenerator() override
      {
         DestroySwapchain();
         for (const HANDLE event : {watcher_event, present_event})
         {
            if (event)
            {
               CloseHandle(event);
            }
         }
      }

      Microsoft::WRL::ComPtr<IDXGISwapChain4> CreateSwapchain(IDXGIFactory2* factory, ID3D12CommandQueue* game_queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen_desc) override
      {
         queue = game_queue;
         // A queue of its own, or the shown frames would wait behind the game's next one
         const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT, .Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH};
         if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&present_queue))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&present_fence))) ||
             FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_in))) || !CreateLists(hudless_allocators, &hudless_list) || !CreateLists(present_allocators, &present_list))
         {
            failure = "The graphics driver refused its D3D12 objects";
            return nullptr;
         }
         DXGI_SWAP_CHAIN_DESC1 inner_desc = desc;
         inner_desc.BufferCount = (std::max)(desc.BufferCount, MIN_BUFFER_COUNT);
         Microsoft::WRL::ComPtr<IDXGISwapChain1> swapchain1;
         Microsoft::WRL::ComPtr<IDXGISwapChain4> created;
         if (const HRESULT result = factory->CreateSwapChainForHwnd(present_queue.Get(), window, &inner_desc, fullscreen_desc, nullptr, &swapchain1); FAILED(result) || FAILED(swapchain1.As(&created)))
         {
            failure = "DXGI couldn't create its swapchain";
            Log(reshade::log::level::error, "DXGI couldn't create the frame generation's swapchain (0x%08X)", unsigned(result));
            return nullptr;
         }
         swapchain = created.Get();
         quits = false;
         watcher = std::thread(&BridgeGenerator::Watch, this);
         presenter = std::thread(&BridgeGenerator::Show, this);
         return created;
      }

      ID3D12Resource* GetPresentTarget() override
      {
         if (!swapchain || (!textures[0][Bridge::FRAME] && !CreateFrameTextures()))
         {
            return nullptr;
         }
         std::unique_lock lock(mutex);
         changed.wait_for(lock, std::chrono::milliseconds(MAX_WAIT_MS), [this]
            { return shown + Bridge::SLOTS > next_frame; });
         return textures[next_frame % Bridge::SLOTS][Bridge::FRAME].Get();
      }

      bool Prepare(ID3D12GraphicsCommandList* list, const PrepareDesc& desc) override
      {
         is_prepared = false;
         if (!wanted_encoding || !textures[0][Bridge::FRAME] || start_failure)
         {
            return false; // The encoding is known from the first present on
         }
         const D3D12_RESOURCE_DESC depth_desc = desc.depth->GetDesc();
         const D3D12_RESOURCE_DESC motion_vectors_desc = desc.motion_vectors->GetDesc();
         const Inputs wanted_inputs = {
            .width = uint32_t(depth_desc.Width),
            .height = depth_desc.Height,
            .motion_vectors_width = uint32_t(motion_vectors_desc.Width),
            .motion_vectors_height = motion_vectors_desc.Height,
            .depth_format = depth_desc.Format,
            .motion_vectors_format = motion_vectors_desc.Format,
            .hdr = *wanted_encoding != ColorEncoding::SRGB,
            .inverted_depth = desc.inverted_depth,
            .mvs_jittered = desc.mvs_jittered,
            .generated_frames = wanted_multiplier - 1,
         };
         if (!process || wanted_inputs != inputs)
         {
            StopHelper();
            inputs = wanted_inputs;
            StartHelper();
            return false;
         }
         ReadReply();
         if (!is_ready)
         {
            return false;
         }

         const auto& slot = textures[next_frame % Bridge::SLOTS];
         Copy(list, slot[Bridge::DEPTH].Get(), desc.depth, INPUT_READ_STATE);
         Copy(list, slot[Bridge::MOTION_VECTORS].Get(), desc.motion_vectors, INPUT_READ_STATE);

         const CameraVectors camera = GetCameraVectors(desc);
         message = {
            .reset = NeedsReset(desc),
            .frame_ms = desc.frame_ms,
            .render_width = desc.render_width,
            .render_height = desc.render_height,
            .jitter_x = desc.jitter_x,
            .jitter_y = desc.jitter_y,
            .mvs_x_scale = desc.mvs_x_scale,
            .mvs_y_scale = desc.mvs_y_scale,
            .near_plane = desc.near_plane,
            .far_plane = desc.far_plane,
            .vert_fov = desc.vert_fov,
         };
         std::copy_n(desc.view, 16, message.view);
         std::copy_n(desc.projection, 16, message.projection);
         std::copy_n(camera.right, 3, message.camera_right);
         std::copy_n(camera.up, 3, message.camera_up);
         std::copy_n(camera.forward, 3, message.camera_forward);
         std::copy_n(camera.position, 3, message.camera_position);
         last_prepared_frame_id = desc.frame_id;
         is_prepared = true;
         return true;
      }

      const char* Configure(const PresentDesc& desc) override
      {
         configured = desc;
         wanted_encoding = desc.encoding;
         wanted_multiplier = limits.Clamp(desc.multiplier);
         stats.real++;
         if (process)
         {
            ReadReply();
         }
         if (helper_died.load(std::memory_order_relaxed) && !start_failure)
         {
            StopHelper();
            start_failure = "Its helper stopped, see Luma-FrameGeneration.log next to the game's executable";
            Log(reshade::log::level::error, "The helper stopped, see Luma-FrameGeneration.log next to the game's executable");
         }
         if (start_failure)
         {
            return start_failure;
         }
         return desc.generate && !is_ready ? "It's being started" : nullptr;
      }

      HRESULT PresentTarget(UINT sync_interval, UINT flags) override
      {
         const uint64_t n = next_frame;
         const bool generates = std::exchange(is_prepared, false) && configured.generate && is_ready && process;
         if (generates)
         {
            message.n = n;
            message.has_hudless = configured.hudless != nullptr;
            message.debug_flags = configured.debug_flags;
            message.scrgb = configured.encoding == ColorEncoding::SCRGB;
            message.max_nits = configured.max_nits;
            if (configured.hudless)
            {
               // The allocator's last frame is the slot's, which was shown
               ID3D12CommandAllocator* const allocator = hudless_allocators[n % Bridge::SLOTS].Get();
               allocator->Reset();
               hudless_list->Reset(allocator, nullptr);
               Copy(hudless_list.Get(), textures[n % Bridge::SLOTS][Bridge::HUDLESS].Get(), configured.hudless, D3D12_RESOURCE_STATE_COMMON);
               hudless_list->Close();
               ID3D12CommandList* const lists[] = {hudless_list.Get()};
               queue->ExecuteCommandLists(1, lists);
            }
         }
         queue->Signal(fence_in.Get(), n);
         DWORD written = 0;
         const bool sent = generates && WriteFile(pipe, &message, sizeof(message), &written, nullptr);
         if (generates && !sent)
         {
            helper_died = true;
         }
         const uint32_t generated = (sent ? inputs.generated_frames : 0);
         stats.generated += generated;
         {
            const std::lock_guard lock(mutex);
            submitted_frames.push_back({.n = n, .generated = generated, .sync_interval = sync_interval, .flags = flags});
         }
         changed.notify_all();
         next_frame++;

         if (configured.fps_limit > 0.f)
         {
            const double interval_ms = (1 + generated) * 1000.0 / configured.fps_limit;
            const double now_ms = FramePacer::GetTimeMs();
            limited_ms = (std::max)(limited_ms + interval_ms, now_ms - interval_ms); // A late frame doesn't get its time back later
            FramePacer::SleepUntil(limited_ms);
         }
         return present_result;
      }

      // The game only leaves the GPU to others between its command lists: at a normal priority the shown frames came late with the GPU at its limit
      int GetGameGpuPriority() const override
      {
         constexpr int LOWEST_PRIORITY = -7;
         return LOWEST_PRIORITY;
      }

      void ReleaseFrameResources() override
      {
         StopHelper();
         start_failure = nullptr; // The next frames try again
         wanted_encoding.reset();
         configured = {};
         for (auto& slot : textures)
         {
            slot[Bridge::FRAME].Reset();
            slot[Bridge::HUDLESS].Reset();
         }
      }

      void DestroySwapchain() override
      {
         if (!swapchain)
         {
            return;
         }
         ReleaseFrameResources();
         {
            const std::lock_guard lock(mutex);
            quits = true;
         }
         changed.notify_all();
         watcher.join();
         presenter.join();
         DrainQueue(present_queue.Get());
         swapchain = nullptr;
      }

   private:
      static constexpr UINT MIN_BUFFER_COUNT = 4;
      static constexpr uint32_t PRESENT_LISTS = 8;
      static constexpr DWORD MAX_WAIT_MS = 1000; // For a frame of the GPU, so a dead helper or a removed device can't hang the game

      // What the helper's generator and its textures are made for
      struct Inputs
      {
         uint32_t width = 0, height = 0, motion_vectors_width = 0, motion_vectors_height = 0;
         DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN, motion_vectors_format = DXGI_FORMAT_UNKNOWN;
         bool hdr = false, inverted_depth = false, mvs_jittered = false;
         uint32_t generated_frames = 1;

         bool operator==(const Inputs&) const = default;
      };

      struct SubmittedFrame
      {
         uint64_t n = 0;
         uint32_t generated = 0;
         UINT sync_interval = 0, flags = 0;
         double done_ms = 0.0; // When its generated frames were done, or the frame itself without any
      };

      bool CreateLists(std::span<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>> allocators, Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>* list)
      {
         for (Microsoft::WRL::ComPtr<ID3D12CommandAllocator>& allocator : allocators)
         {
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))))
            {
               return false;
            }
         }
         return SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(list->ReleaseAndGetAddressOf()))) && SUCCEEDED((*list)->Close());
      }

      // Both go back to the states they were in ("target" to COMMON)
      static void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* target, ID3D12Resource* source, D3D12_RESOURCE_STATES source_state)
      {
         D3D12_RESOURCE_BARRIER barriers[] = {
            MakeTransition(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
            MakeTransition(source, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE),
         };
         list->ResourceBarrier(UINT(std::size(barriers)), barriers);
         list->CopyResource(target, source);
         for (D3D12_RESOURCE_BARRIER& barrier : barriers)
         {
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
         }
         list->ResourceBarrier(UINT(std::size(barriers)), barriers);
      }

      bool CreateSharedTexture(uint32_t width, uint32_t height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, Microsoft::WRL::ComPtr<ID3D12Resource>* texture)
      {
         const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
         const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {.Count = 1}, .Flags = flags};
         const HRESULT result = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(texture->ReleaseAndGetAddressOf()));
         if (FAILED(result))
         {
            Log(reshade::log::level::error, "D3D12 refused a shared %ux%u texture (format %u, 0x%08X)", width, height, unsigned(format), unsigned(result));
         }
         return SUCCEEDED(result);
      }

      // In the swapchain's current size and format
      bool CreateFrameTextures()
      {
         if (FAILED(swapchain->GetDesc1(&frame_desc)))
         {
            return false;
         }
         for (auto& slot : textures)
         {
            if (!CreateSharedTexture(frame_desc.Width, frame_desc.Height, frame_desc.Format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, &slot[Bridge::FRAME]) ||
                !CreateSharedTexture(frame_desc.Width, frame_desc.Height, frame_desc.Format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, &slot[Bridge::HUDLESS]))
            {
               textures[0][Bridge::FRAME].Reset();
               return false;
            }
         }
         return true;
      }

      // A handle in the helper's process, 0 if it couldn't be made
      uint64_t Share(ID3D12DeviceChild* object) const
      {
         HANDLE handle = nullptr;
         HANDLE remote_handle = nullptr;
         if (FAILED(device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &handle)))
         {
            return 0;
         }
         DuplicateHandle(GetCurrentProcess(), handle, process, &remote_handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
         CloseHandle(handle);
         return uint64_t(uintptr_t(remote_handle));
      }

      // Its stdin is "pipe", its output goes to the log next to the exe. It ends with the game ("job").
      bool StartProcess()
      {
         wchar_t path[MAX_PATH] = {};
         GetModuleFileNameW(nullptr, path, MAX_PATH);
         const std::filesystem::path directory = std::filesystem::path(path).parent_path();
         const std::filesystem::path helper_path = directory / SRBridgeProtocol::kHelperName;
         job = CreateJobObjectW(nullptr, nullptr);
         JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits = {};
         job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
         SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
         HANDLE pipe_read = nullptr;
         if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &job_limits, sizeof(job_limits)) || !CreatePipe(&pipe_read, &pipe, &inherit, 0))
         {
            return false;
         }
         SetHandleInformation(pipe, HANDLE_FLAG_INHERIT, 0);
         const HANDLE log_file = CreateFileW((directory / Bridge::LOG_NAME).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, CREATE_ALWAYS, 0, nullptr);
         const HANDLE output = (log_file != INVALID_HANDLE_VALUE ? log_file : nullptr);
         STARTUPINFOW startup = {.cb = sizeof(startup), .dwFlags = STARTF_USESTDHANDLES, .hStdInput = pipe_read, .hStdOutput = output, .hStdError = output};
         std::wstring command = L"\"" + helper_path.wstring() + L"\" " + Bridge::HELPER_ARGUMENT;
         PROCESS_INFORMATION process_info = {};
         // Suspended until it's in the job, so it can't outlive the game
         bool started = CreateProcessW(helper_path.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, directory.c_str(), &startup, &process_info);
         if (started)
         {
            process = process_info.hProcess;
            started = AssignProcessToJobObject(job, process) && ResumeThread(process_info.hThread) != DWORD(-1);
            if (!started)
            {
               TerminateProcess(process, 0);
            }
            CloseHandle(process_info.hThread);
         }
         CloseHandle(pipe_read);
         if (output)
         {
            CloseHandle(output);
         }
         return started;
      }

      // Starts the helper for "inputs". It's ready once "ReadReply()" says so.
      void StartHelper()
      {
         const uint32_t used_textures = Bridge::GENERATED + inputs.generated_frames;
         bool created = SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(fence_out.ReleaseAndGetAddressOf()))); // A new one, as a failed helper leaves it at UINT64_MAX
         for (auto& slot : textures)
         {
            created = created && CreateSharedTexture(inputs.width, inputs.height, inputs.depth_format, D3D12_RESOURCE_FLAG_NONE, &slot[Bridge::DEPTH]) &&
                      CreateSharedTexture(inputs.motion_vectors_width, inputs.motion_vectors_height, inputs.motion_vectors_format, D3D12_RESOURCE_FLAG_NONE, &slot[Bridge::MOTION_VECTORS]);
            for (uint32_t i = Bridge::GENERATED; i < used_textures; i++)
            {
               created = created && CreateSharedTexture(frame_desc.Width, frame_desc.Height, frame_desc.Format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &slot[i]);
            }
         }
         if (!created)
         {
            start_failure = "The graphics driver refused its textures";
            return;
         }
         if (!StartProcess())
         {
            StopHelper();
            start_failure = "Its helper couldn't start";
            Log(reshade::log::level::error, "The helper couldn't start (error %u)", unsigned(GetLastError()));
            return;
         }

         const LUID luid = device->GetAdapterLuid();
         Bridge::Start start = {
            .dlss = type == Type::DLSS,
            .luid_low = luid.LowPart,
            .luid_high = luid.HighPart,
            .width = frame_desc.Width,
            .height = frame_desc.Height,
            .format = uint32_t(frame_desc.Format),
            .input_width = inputs.width,
            .input_height = inputs.height,
            .hdr = inputs.hdr,
            .inverted_depth = inputs.inverted_depth,
            .mvs_jittered = inputs.mvs_jittered,
            .generated_frames = inputs.generated_frames,
         };
         bool shared = true;
         for (uint32_t slot = 0; slot < Bridge::SLOTS; slot++)
         {
            for (uint32_t i = 0; i < used_textures; i++)
            {
               start.textures[slot][i] = Share(textures[slot][i].Get());
               shared &= start.textures[slot][i] != 0;
            }
         }
         start.fence_in = Share(fence_in.Get());
         start.fence_out = Share(fence_out.Get());
         if (const HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Bridge::Reply), nullptr))
         {
            HANDLE remote_mapping = nullptr;
            DuplicateHandle(GetCurrentProcess(), mapping, process, &remote_mapping, 0, FALSE, DUPLICATE_SAME_ACCESS);
            start.reply = uint64_t(uintptr_t(remote_mapping));
            reply = static_cast<Bridge::Reply*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(Bridge::Reply)));
            CloseHandle(mapping);
         }
         DWORD written = 0;
         if (!shared || !start.fence_in || !start.fence_out || !start.reply || !reply || !WriteFile(pipe, &start, sizeof(start), &written, nullptr))
         {
            StopHelper();
            start_failure = "Its helper couldn't get the shared textures";
            Log(reshade::log::level::error, "The helper couldn't get the shared textures");
            return;
         }
         Log(reshade::log::level::info, "Started the helper for %s, %ux%u, %u generated per rendered frame", start.dlss ? "DLSS" : "FSR", start.width, start.height, start.generated_frames);
      }

      void ReadReply()
      {
         if (is_ready || !process)
         {
            return;
         }
         const uint32_t reply_state = reply->state.load(std::memory_order_acquire);
         if (reply_state == Bridge::Reply::READY)
         {
            is_ready = true;
            version = std::string(reply->version_name, strnlen(reply->version_name, sizeof(reply->version_name)));
            if (type == Type::DLSS)
            {
               limits.max_multiplier = (std::clamp)(reply->max_generated + 1, 2u, MAX_MULTIPLIER);
            }
            Log(reshade::log::level::info, "The helper is ready (%s), up to %u frames per rendered one", version.c_str(), limits.max_multiplier);
         }
         else if (reply_state == Bridge::Reply::FAILED || WaitForSingleObject(process, 0) == WAIT_OBJECT_0)
         {
            StopHelper();
            start_failure = (type == Type::DLSS ? "DLSS refused to start, see Luma-FrameGeneration.log next to the game's executable" : "FSR refused to start, see Luma-FrameGeneration.log next to the game's executable");
            Log(reshade::log::level::error, "%s", start_failure);
         }
      }

      // Waits until every frame that was handed over is shown, as they can still need the helper's textures
      void StopHelper()
      {
         {
            std::unique_lock lock(mutex);
            changed.wait_for(lock, std::chrono::milliseconds(MAX_WAIT_MS), [this]
               { return shown + 1 >= next_frame || quits; });
         }
         if (queue)
         {
            DrainQueue(queue.Get());
         }
         if (pipe)
         {
            CloseHandle(pipe); // EOF: it ends by itself
         }
         if (process)
         {
            WaitForSingleObject(process, 500);
            CloseHandle(process);
         }
         if (job)
         {
            CloseHandle(job); // Ends it if it still runs
         }
         if (reply)
         {
            UnmapViewOfFile(reply);
         }
         pipe = process = job = nullptr;
         reply = nullptr;
         is_ready = false;
         is_prepared = false;
         helper_died = false;
         for (auto& slot : textures)
         {
            for (uint32_t i = Bridge::DEPTH; i < Bridge::TEXTURE_COUNT; i++)
            {
               slot[i].Reset();
            }
         }
      }

      // The next of "frames", false once the generator goes
      bool Take(std::deque<SubmittedFrame>* frames, SubmittedFrame* frame)
      {
         std::unique_lock lock(mutex);
         changed.wait(lock, [&]
            { return quits || !frames->empty(); });
         if (frames->empty())
         {
            return false;
         }
         *frame = frames->front();
         frames->pop_front();
         return true;
      }

      static bool WaitForFence(ID3D12Fence* fence, uint64_t value, HANDLE event)
      {
         return fence->GetCompletedValue() >= value || (SUCCEEDED(fence->SetEventOnCompletion(value, event)) && WaitForSingleObject(event, MAX_WAIT_MS) == WAIT_OBJECT_0);
      }

      // The watcher's thread. The presenter can't take the times itself: its own delays would end up in the pace it follows.
      void Watch()
      {
         SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
         SubmittedFrame frame;
         while (Take(&submitted_frames, &frame))
         {
            // The helper can go without a signal
            if (frame.generated > 0 && (!WaitForFence(fence_out.Get(), frame.n, watcher_event) || fence_out->GetCompletedValue() == UINT64_MAX))
            {
               frame.generated = 0;
               helper_died = true;
            }
            WaitForFence(fence_in.Get(), frame.n, watcher_event);
            frame.done_ms = FramePacer::GetTimeMs();
            {
               const std::lock_guard lock(mutex);
               done_frames.push_back(frame);
            }
            changed.notify_all();
         }
      }

      // Copies into the current buffer, the only one D3D12 allows writing to, and only on the swapchain's queue. This is long before it's shown, so the present has no GPU work to wait for.
      void CopyToSwapchain(ID3D12Resource* source)
      {
         Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
         const uint32_t index = uint32_t(present_value % PRESENT_LISTS);
         WaitForFence(present_fence.Get(), present_value + 1 - (std::min)(present_value + 1, uint64_t(PRESENT_LISTS)), present_event);
         ID3D12CommandAllocator* const allocator = present_allocators[index].Get();
         if (FAILED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))) || FAILED(allocator->Reset()) || FAILED(present_list->Reset(allocator, nullptr)))
         {
            return;
         }
         // The buffer's PRESENT is COMMON
         Copy(present_list.Get(), buffer.Get(), source, D3D12_RESOURCE_STATE_COMMON);
         present_list->Close();
         ID3D12CommandList* const lists[] = {present_list.Get()};
         present_queue->ExecuteCommandLists(1, lists);
         present_queue->Signal(present_fence.Get(), ++present_value);
      }

      void ShowBuffer(const SubmittedFrame& frame)
      {
         const bool tears = frame.sync_interval == 0 && (frame_desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0; // Also what VRR needs in a window
         present_result = swapchain->Present(frame.sync_interval, (frame.flags & ~DXGI_PRESENT_ALLOW_TEARING) | (tears ? DXGI_PRESENT_ALLOW_TEARING : 0));
      }

      // The presenter's thread
      void Show()
      {
         SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
         constexpr double MAX_FRAME_MS = 100.0; // Longer ones are loading or a pause, not a pace to follow
         constexpr double SMOOTHING = 0.1;
         constexpr double CATCH_UP = 0.8;           // Of the pace, for late frames. Shown at once instead, they'd come in pairs.
         constexpr double MARGIN = 0.05;            // Of a rendered frame, for the jitter of both clocks
         constexpr double MULTI_FRAME_PHASE = 0.15; // Of a rendered frame. DLSS holds the GPU for about 2 ms without a break, right when one of many frames is due: this moves them off it.
         double average_ms = 0.0, copy_ms = 0.0;    // Of a rendered frame, and of the copy to the swapchain
         double last_done_ms = 0.0, last_shown_ms = 0.0;
         SubmittedFrame frame;
         while (Take(&done_frames, &frame))
         {
            const double frame_ms = frame.done_ms - last_done_ms;
            last_done_ms = frame.done_ms;
            if (frame_ms > MAX_FRAME_MS)
            {
               average_ms = 0.0;
               last_shown_ms = 0.0;
            }
            else
            {
               average_ms = (average_ms > 0.0 ? std::lerp(average_ms, frame_ms, SMOOTHING) : frame_ms);
            }
            const auto& slot = textures[frame.n % Bridge::SLOTS];
            const uint32_t generated = (average_ms > 0.0 ? frame.generated : 0);
            const double copy_start_ms = FramePacer::GetTimeMs();
            CopyToSwapchain(slot[generated > 0 ? Bridge::GENERATED : Bridge::FRAME].Get());
            WaitForFence(present_fence.Get(), present_value, present_event);
            const double last_copy_ms = FramePacer::GetTimeMs() - copy_start_ms;
            copy_ms = (copy_ms > 0.0 ? std::lerp(copy_ms, last_copy_ms, SMOOTHING) : last_copy_ms);
            if (generated > 0)
            {
               const double step_ms = average_ms / (1 + generated);
               const double earliest_ms = frame.done_ms + copy_ms + average_ms * (MARGIN + (generated > 1 ? MULTI_FRAME_PHASE : 0.0));
               // A little faster than the pace, or a delay would stay for good
               const double cadence_ms = (last_shown_ms > 0.0 ? last_shown_ms + step_ms - average_ms * 0.02 : earliest_ms);
               double target_ms = (std::max)((std::clamp)(cadence_ms, earliest_ms, earliest_ms + step_ms * 0.75), last_shown_ms + step_ms * CATCH_UP);
               for (uint32_t i = 1; i <= generated; i++)
               {
                  FramePacer::SleepUntil(target_ms);
                  ShowBuffer(frame);
                  CopyToSwapchain(slot[i < generated ? Bridge::GENERATED + i : Bridge::FRAME].Get());
                  const bool is_behind = [this]
                  {
                     const std::lock_guard lock(mutex);
                     return !done_frames.empty();
                  }();
                  target_ms += step_ms * (is_behind ? CATCH_UP : 1.0);
               }
               FramePacer::SleepUntil(target_ms);
               last_shown_ms = target_ms;
            }
            else
            {
               last_shown_ms = 0.0;
            }
            ShowBuffer(frame);
            WaitForFence(present_fence.Get(), present_value, present_event); // The game draws into the slot again
            {
               const std::lock_guard lock(mutex);
               shown = frame.n;
            }
            changed.notify_all();
         }
      }

      const Type type;
      Microsoft::WRL::ComPtr<ID3D12Device> device;
      Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue; // The one the game's frames are copied on
      IDXGISwapChain4* swapchain = nullptr;             // Borrowed, "DestroySwapchain()" comes before its last release
      DXGI_SWAP_CHAIN_DESC1 frame_desc = {};            // Of "textures"
      Microsoft::WRL::ComPtr<ID3D12Resource> textures[Bridge::SLOTS][Bridge::TEXTURE_COUNT];
      Microsoft::WRL::ComPtr<ID3D12Fence> fence_in, fence_out; // Reach the frame's number once it's drawn, and once it's generated
      Microsoft::WRL::ComPtr<ID3D12CommandAllocator> hudless_allocators[Bridge::SLOTS];
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> hudless_list;

      // The game's thread
      uint64_t next_frame = 1; // The one that is being drawn
      Inputs inputs;
      Bridge::Frame message;
      bool is_prepared = false; // "message" is of the frame being drawn
      PresentDesc configured;
      std::optional<ColorEncoding> wanted_encoding;
      uint32_t wanted_multiplier = 2;
      double limited_ms = 0.0; // When the last present was allowed to return
      const char* start_failure = nullptr;

      // The helper
      HANDLE job = nullptr, process = nullptr, pipe = nullptr;
      const Bridge::Reply* reply = nullptr;
      bool is_ready = false;
      std::atomic<bool> helper_died = false;

      std::mutex mutex; // Of the next ones
      std::condition_variable changed;
      std::deque<SubmittedFrame> submitted_frames; // For the watcher
      std::deque<SubmittedFrame> done_frames;      // For the presenter
      uint64_t shown = 0;
      bool quits = false;

      std::thread watcher, presenter;
      HANDLE watcher_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

      // The presenter's thread
      Microsoft::WRL::ComPtr<ID3D12CommandQueue> present_queue;
      Microsoft::WRL::ComPtr<ID3D12Fence> present_fence;
      Microsoft::WRL::ComPtr<ID3D12CommandAllocator> present_allocators[PRESENT_LISTS];
      Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> present_list;
      uint64_t present_value = 0;
      HANDLE present_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      std::atomic<HRESULT> present_result = S_OK; // Of the last one, which the game gets from its next
   };
} // namespace FrameGeneration
