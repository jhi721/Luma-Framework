// Runs the 32-bit games' frame generation between two real processes on a card: this client (Win32, as the games) with Core's D3D12BridgeFG.cpp, on the
// D3D12 device a game's D3D11 proxy has, and the x64 Luma-Upscaler.exe next to it. "Run.cmd" builds and runs it. The exit code is the failure count.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <format>
#include <mutex>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include "Effects/FrameGeneration/D3D12/D3D12BridgeFG.hpp"
#include "Effects/FrameGeneration/FGBridgeProcess.hpp"
#include "Effects/FrameGeneration/FramePacing.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

// The window needn't be in front of the user's: the client is told that it is
namespace {
HWND front_window = nullptr;
}

#define GetForegroundWindow() front_window
// The session's insides are in its source, and its presenter's queue is the only one that can read what is shown
#define private public
#include "Effects/FrameGeneration/D3D12/D3D12BridgeFG.cpp"
#undef private
#undef GetForegroundWindow

using namespace Luma::Effects::FG;
using Luma::Effects::LowLatency::GetTimeMs;
using Luma::Effects::LowLatency::SleepUntil;

// ---- Core's services ----

namespace {
int failures = 0;
std::string last_notification;

void Report(bool passed, const std::string& what, const std::string& details = "")
{
   std::printf("%s %s%s%s\n", passed ? "  ok  " : "FAILED", what.c_str(), details.empty() ? "" : ": ", details.c_str());
   failures += passed ? 0 : 1;
}

void Require(bool passed, const char* what)
{
   if (passed)
      return;
   Report(false, what);
   ExitProcess(UINT(failures));
}
} // namespace

namespace Luma {
void Log::Write(Level level, std::string_view message)
{
   std::printf("log %d: %.*s\n", int(level), int(message.size()), message.data());
}

std::filesystem::path System::Modules::GetSelfDirectory()
{
   wchar_t path[MAX_PATH];
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   return std::filesystem::path(path).parent_path();
}

bool System::Modules::IsWine() { return false; }

std::filesystem::path System::Paths::GetRuntimeDirectory(std::wstring_view component, std::wstring_view, std::wstring_view)
{
   return System::Modules::GetSelfDirectory() / L"Luma" / L"Bin" / component;
}

void Notifications::Post(Kind, std::string message, Duration)
{
   std::printf("notification: %s\n", message.c_str());
   last_notification = std::move(message);
}

Hooks::Scope::Guard::Guard() = default;
Hooks::Scope::Guard::~Guard() = default;

Provider Effects::FG::GetProvider() { return Provider::Count; } // One that the user chose: DLSS isn't replaced by FSR

bool Effects::FG::ShouldGenerate() { return false; }

uint32_t Effects::FG::ClampGeneratedFrames(uint32_t requested, const Capabilities& capabilities) { return std::clamp(requested, 1u, capabilities.max_generated_frames); }
} // namespace Luma

// ---- What reaches the screen ----

namespace {
constexpr UINT WIDTH = 1280, HEIGHT = 720;
constexpr LONG BOX_WIDTH = 160;
constexpr float SPEED = 8.f; // Of the box, in pixels per rendered frame
constexpr double FRAME_MS = 1000. / 60.;

struct Shown
{
   double time_ms = 0.;
   double position = -1.; // Of the box, -1 if it isn't there
};

struct Recorder
{
   static constexpr uint32_t ROWS = 1024;

   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue; // The swapchain's
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   ComPtr<ID3D12Fence> fence;
   ComPtr<ID3D12Resource> readback;
   const std::byte* data = nullptr;
   std::vector<double> times;
   UINT width = 0; // Of the last one. The rest of a row has what an earlier, wider one left.
   static constexpr UINT PITCH = (WIDTH * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) / D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;

   void Create(ID3D12Device* from)
   {
      device = from;
      const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = UINT64(PITCH) * ROWS, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {.Count = 1}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
      void* mapped = nullptr;
      Require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) && SUCCEEDED(readback->Map(0, nullptr, &mapped)) &&
            SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
            SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) && SUCCEEDED(list->Close()) &&
            SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))),
         "the recorder");
      data = static_cast<const std::byte*>(mapped);
   }

   // On the presenter's thread: the middle row of what it's about to show. It waits for the copy, about 0.1 ms.
   void Record(IDXGISwapChain4* swapchain)
   {
      const size_t index = times.size();
      if (index >= ROWS)
         return;
      times.push_back(GetTimeMs());
      ComPtr<ID3D12Resource> buffer;
      if (FAILED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))) || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)))
         return;
      const D3D12_RESOURCE_DESC desc = buffer->GetDesc();
      width = UINT(desc.Width);
      D3D12_RESOURCE_BARRIER barrier = {.Transition = {buffer.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE}};
      list->ResourceBarrier(1, &barrier);
      const D3D12_TEXTURE_COPY_LOCATION target = {readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = {UINT64(PITCH) * index, {desc.Format, UINT(desc.Width), 1, 1, PITCH}}}};
      const D3D12_TEXTURE_COPY_LOCATION source = {buffer.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
      const D3D12_BOX row = {0, desc.Height / 2, 0, UINT(desc.Width), desc.Height / 2 + 1, 1};
      list->CopyTextureRegion(&target, 0, 0, 0, &source, &row);
      std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      list->ResourceBarrier(1, &barrier);
      list->Close();
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      queue->Signal(fence.Get(), index + 1);
      fence->SetEventOnCompletion(index + 1, nullptr);
   }

   std::vector<Shown> Get() const
   {
      std::vector<Shown> result;
      for (size_t i = 0; i < times.size(); i++)
      {
         const auto* pixel = reinterpret_cast<const uint8_t*>(data + PITCH * i);
         double sum = 0., weight = 0.;
         for (UINT x = 0; x < width; x++, pixel += 4)
         {
            const double red = std::max(0, int(pixel[0]) - int(pixel[2])); // The background is blue
            sum += red * x;
            weight += red;
         }
         result.push_back({times[i], weight > 0. ? sum / weight : -1.});
      }
      return result;
   }
} recorder;

using PresentFunction = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain4*, UINT, UINT);
PresentFunction real_present = nullptr;
void** real_functions = nullptr;

HRESULT STDMETHODCALLTYPE RecordPresent(IDXGISwapChain4* swapchain, UINT sync_interval, UINT flags)
{
   recorder.Record(swapchain);
   return real_present(swapchain, sync_interval, flags);
}

// Only this object's: DXGI's functions stay as they are
void WatchPresents(IDXGISwapChain4* swapchain)
{
   constexpr size_t FUNCTIONS = 41, PRESENT = 8; // Of IDXGISwapChain4
   static void* table[FUNCTIONS];
   void**& own = *reinterpret_cast<void***>(swapchain);
   std::copy_n(own, FUNCTIONS, table);
   real_functions = own;
   real_present = reinterpret_cast<PresentFunction>(table[PRESENT]);
   table[PRESENT] = reinterpret_cast<void*>(&RecordPresent);
   own = table;
}

// Its last release calls more than the interface has
void UnwatchPresents(IDXGISwapChain4* swapchain) { *reinterpret_cast<void***>(swapchain) = real_functions; }

DWORD FindHelper()
{
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   PROCESSENTRY32W entry = {.dwSize = sizeof(entry)};
   DWORD found = 0;
   for (BOOL more = Process32FirstW(snapshot, &entry); more && !found; more = Process32NextW(snapshot, &entry))
      if (entry.th32ParentProcessID == GetCurrentProcessId() && _wcsicmp(entry.szExeFile, L"Luma-Upscaler.exe") == 0)
         found = entry.th32ProcessID;
   CloseHandle(snapshot);
   return found;
}

// ---- The game ----

// A red box that moves right over a blue background, by clears alone
struct Game
{
   static constexpr uint32_t LISTS = 4;

   ComPtr<IDXGIFactory4> factory;
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12CommandAllocator> allocators[LISTS];
   ComPtr<ID3D12GraphicsCommandList> list;
   ComPtr<ID3D12Fence> fence;
   ComPtr<ID3D12DescriptorHeap> heap;
   ComPtr<ID3D12Resource> depth, motion;
   uint64_t frames = 0;
   UINT width = WIDTH, height = HEIGHT;
   D3D12::BridgeFG::State state;
   Config config = {.generate = true, .generated_frames = 1};
   ComPtr<IDXGISwapChain1> swapchain;
   double next_ms = 0.;

   D3D12_CPU_DESCRIPTOR_HANDLE GetView(UINT index) const { return {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)}; }

   ComPtr<ID3D12Resource> CreateTarget(DXGI_FORMAT format, UINT view)
   {
      const D3D12_HEAP_PROPERTIES properties = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width / 2, .Height = height / 2, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {.Count = 1}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      ComPtr<ID3D12Resource> target;
      Require(SUCCEEDED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target))), "a target");
      device->CreateRenderTargetView(target.Get(), nullptr, GetView(view));
      return target;
   }

   // It renders at half of the output's size
   void CreateInputs()
   {
      depth = CreateTarget(DXGI_FORMAT_R32_FLOAT, 0);
      motion = CreateTarget(DXGI_FORMAT_R16G16_FLOAT, 1);
   }

   bool Resize(UINT to_width, UINT to_height)
   {
      width = to_width;
      height = to_height;
      Settle();
      fence->SetEventOnCompletion(frames, nullptr);
      CreateInputs();
      return SUCCEEDED(swapchain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING));
   }

   void Create(std::string_view gpu, HWND window, Type type)
   {
      Require(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))), "DXGI");
      ComPtr<IDXGIAdapter1> adapter;
      for (UINT i = 0; !device && SUCCEEDED(factory->EnumAdapters1(i, &adapter)); i++)
      {
         DXGI_ADAPTER_DESC1 desc = {};
         adapter->GetDesc1(&desc);
         if (desc.VendorId == (gpu == "nvidia" ? 0x10DEu : 0x1002u))
            D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
      }
      Require(device != nullptr, "the card's device");
      const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
      const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 3};
      bool made = SUCCEEDED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) && SUCCEEDED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap))) &&
         SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
      for (ComPtr<ID3D12CommandAllocator>& allocator : allocators)
         made = made && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
      made = made && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))) && SUCCEEDED(list->Close());
      Require(made, "the game's objects");
      CreateInputs();

      state.type = type;
      Require(D3D12::BridgeFG::Load(state, device.Get()).has_value(), "the helper and its libraries are there");
      const DXGI_SWAP_CHAIN_DESC1 desc = {.Width = WIDTH, .Height = HEIGHT, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {.Count = 1}, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD, .Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING};
      auto created = D3D12::BridgeFG::CreateSwapchain(state, {.factory = factory.Get(), .queue = queue.Get(), .window = window, .desc = &desc, .via_d3d11_proxy = true});
      Require(created.has_value(), "the swapchain");
      swapchain = std::move(*created);
      recorder.Create(device.Get());
   }

   void DrawFrame()
   {
      MSG message;
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
         DispatchMessageW(&message);
      next_ms = std::max(next_ms + FRAME_MS, GetTimeMs());
      SleepUntil(next_ms);
      ComPtr<IDXGISwapChain4> current;
      swapchain.As(&current);
      ComPtr<ID3D12Resource> buffer;
      Require(SUCCEEDED(current->GetBuffer(current->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))), "the frame's buffer");
      if (frames >= LISTS)
         fence->SetEventOnCompletion(frames + 1 - LISTS, nullptr);
      ID3D12CommandAllocator* const allocator = allocators[frames % LISTS].Get();
      allocator->Reset();
      list->Reset(allocator, nullptr);
      device->CreateRenderTargetView(buffer.Get(), nullptr, GetView(2));

      const LONG travel = LONG(width) - BOX_WIDTH;
      const LONG x = LONG(double(frames) * SPEED) % travel;
      const bool wraps = frames > 0 && x < LONG(SPEED);
      const LONG render_height = LONG(height / 2);
      const D3D12_RECT box = {x, LONG(height) / 4, x + BOX_WIDTH, LONG(height) * 3 / 4};
      const D3D12_RECT small_box = {x / 2, render_height / 4, (x + BOX_WIDTH) / 2, render_height * 3 / 4};
      constexpr float BLUE[] = {0.f, 0.f, 0.5f, 1.f}, RED[] = {1.f, 0.f, 0.f, 1.f};
      constexpr float FAR_DEPTH[] = {0.001f}, NEAR_DEPTH[] = {0.1f};
      constexpr float STILL[] = {0.f, 0.f};
      const float moves[] = {-SPEED / float(width), 0.f};
      D3D12_RESOURCE_BARRIER barrier = {.Transition = {buffer.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET}};
      list->ResourceBarrier(1, &barrier);
      list->ClearRenderTargetView(GetView(2), BLUE, 0, nullptr);
      list->ClearRenderTargetView(GetView(2), RED, 1, &box);
      list->ClearRenderTargetView(GetView(0), FAR_DEPTH, 0, nullptr);
      list->ClearRenderTargetView(GetView(0), NEAR_DEPTH, 1, &small_box);
      list->ClearRenderTargetView(GetView(1), STILL, 0, nullptr);
      list->ClearRenderTargetView(GetView(1), moves, 1, &small_box);
      std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      list->ResourceBarrier(1, &barrier);

      D3D12::FrameInputs inputs = {.command_list = list.Get(), .depth = depth.Get(), .motion_vectors = motion.Get(), .states = {.depth = D3D12_RESOURCE_STATE_RENDER_TARGET, .motion_vectors = D3D12_RESOURCE_STATE_RENDER_TARGET}};
      FrameConstants& constants = inputs.constants;
      constants.render_size = {width / 2, height / 2};
      constants.output_size = {width, height};
      constants.vert_fov = 1.f;
      constants.near_plane = 0.1f;
      // An infinite reversed projection
      const float y_scale = 1.f / std::tan(0.5f);
      std::ranges::fill(constants.view_to_clip, 0.f);
      constants.view_to_clip[0] = y_scale * float(height) / float(width);
      constants.view_to_clip[5] = y_scale;
      constants.view_to_clip[11] = 1.f;
      constants.view_to_clip[14] = constants.near_plane;
      constants.mvs_scale = {float(width / 2), float(height / 2)};
      constants.frame_index = frames;
      constants.reset = wraps;
      constants.has_camera_matrices = true;
      constants.inverted_depth = true;
      D3D12::BridgeFG::TagFrame(state, config, inputs);
      list->Close();
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      queue->Signal(fence.Get(), ++frames);
      Require(SUCCEEDED(swapchain->Present(0, 0)), "a present");
   }

   uint32_t GetPresented() const { return D3D12::BridgeFG::GetPresentedFrames(state); }

   // Without one if it fails
   bool WaitUntilGenerating()
   {
      const double start = GetTimeMs();
      last_notification.clear();
      while (GetTimeMs() - start < 30000. && last_notification.empty())
      {
         DrawFrame();
         if (GetPresented() == 1 + config.generated_frames)
         {
            std::printf("       generating after %.0f ms\n", GetTimeMs() - start);
            return true;
         }
      }
      return false;
   }

   // How long the frames took, of those shown meanwhile
   std::vector<Shown> Play(int count)
   {
      Settle();
      recorder.times.clear();
      for (int i = 0; i < count; i++)
         DrawFrame();
      Settle();
      return recorder.Get();
   }

   // All of the frames are on screen
   void Settle()
   {
      state.output->CallDrained([] { return S_OK; });
   }
};

void CheckFrames(const std::string& name, const std::vector<Shown>& shown, int rendered, uint32_t per_frame)
{
   const size_t wanted = size_t(rendered) * per_frame;
   Report(shown.size() == wanted, name + ", the count of presents", std::format("{} for {} frames, {} wanted", shown.size(), rendered, wanted));
   if (shown.size() != wanted)
      return;
   // Each one's box is a step further than the last one's, but where it starts again
   const double step = SPEED / per_frame;
   double worst = 0.;
   int wrong = 0, wraps = 0;
   std::vector<double> intervals;
   for (size_t i = 1; i < shown.size(); i++)
   {
      const double moved = shown[i].position - shown[i - 1].position;
      intervals.push_back(shown[i].time_ms - shown[i - 1].time_ms);
      if (moved < -100. || i <= per_frame) // The first frame's are made without a history
      {
         wraps += moved < -100.;
         continue;
      }
      worst = std::max(worst, std::abs(moved - step));
      wrong += std::abs(moved - step) > step * 0.5;
   }
   Report(wrong <= int(wraps * per_frame), name + ", the box moves on in each one", std::format("{} don't, the worst is {:.2f} pixels off a step of {:.2f}, {} new starts", wrong, worst, step, wraps));
   const double mean = std::accumulate(intervals.begin(), intervals.end(), 0.) / double(intervals.size());
   double variance = 0.;
   for (const double interval : intervals)
      variance += (interval - mean) * (interval - mean);
   const double deviation = std::sqrt(variance / double(intervals.size()));
   Report(std::abs(mean - FRAME_MS / per_frame) < 0.5 && deviation < FRAME_MS / per_frame * 0.25, name + ", the pace", std::format("{:.2f} ms on average, {:.2f} ms wanted, the deviation {:.2f} ms", mean, FRAME_MS / per_frame, deviation));
}
} // namespace

int main(int argc, char** argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   if (argc != 3)
      return 1;
   const std::string_view gpu = argv[1];
   const Type type = std::string_view(argv[2]) == "dlss" ? Type::DlssG : Type::FsrFg;
   SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
   const WNDCLASSW window_class = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = L"LumaFGBridgeTest"};
   RegisterClassW(&window_class);
   const HWND window = CreateWindowExW(WS_EX_NOACTIVATE, window_class.lpszClassName, L"Luma FG bridge test", WS_POPUP, 0, 0, WIDTH, HEIGHT, nullptr, nullptr, window_class.hInstance, nullptr);
   ShowWindow(window, SW_SHOWNOACTIVATE);
   front_window = window;

   constexpr int FRAMES = 120;
   Game game;
   game.Create(gpu, window, type);
   recorder.queue = game.state.output->present_queue;
   WatchPresents(game.state.output->GetSwapchain());

   std::printf("Without generated frames\n");
   game.config.generate = false;
   CheckFrames("without generated frames", game.Play(FRAMES), FRAMES, 1);
   Report(FindHelper() == 0, "no helper runs");

   std::printf("With them\n");
   game.config.generate = true;
   const bool generates = game.WaitUntilGenerating();
   Report(generates, "the helper generates", last_notification);
   if (!generates)
      return failures;
   std::printf("       %s, up to %u per frame\n", game.state.capabilities.version.c_str(), game.state.capabilities.max_generated_frames);
   game.Play(30); // The pace settles
   CheckFrames("one generated frame", game.Play(FRAMES), FRAMES, 2);
   if (game.state.capabilities.max_generated_frames >= 3)
   {
      game.config.generated_frames = 3;
      Report(game.WaitUntilGenerating(), "the helper for three generated frames");
      game.Play(30);
      CheckFrames("three generated frames", game.Play(FRAMES), FRAMES, 4);
      game.config.generated_frames = 1;
      Report(game.WaitUntilGenerating(), "the helper for one again");
   }

   std::printf("Another window in front\n");
   front_window = GetDesktopWindow();
   CheckFrames("another window in front", game.Play(30), 30, 1);
   front_window = window;
   Report(game.WaitUntilGenerating(), "it generates again");

   std::printf("Another size\n");
   Report(game.Resize(960, 540), "the resize");
   Report(game.WaitUntilGenerating(), "the helper for the other size");
   game.Play(30);
   CheckFrames("another size", game.Play(60), 60, 2);

   std::printf("A helper that ends\n");
   last_notification.clear();
   const HANDLE helper = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, FindHelper());
   Report(helper && TerminateProcess(helper, 9) && WaitForSingleObject(helper, 10000) == WAIT_OBJECT_0, "it's ended");
   const double before = GetTimeMs();
   const std::vector<Shown> left = game.Play(30);
   Report(left.size() == 30 && GetTimeMs() - before < 2500., "the frames go on without it", std::format("{} in {:.0f} ms", left.size(), GetTimeMs() - before));
   Report(last_notification.contains("its helper stopped"), "why there are no generated ones", last_notification);

   std::printf("The end\n");
   game.config.generate = false; // Off and on again is another try
   game.DrawFrame();
   game.config.generate = true;
   Report(game.WaitUntilGenerating(), "it generates after off and on");
   game.Settle();
   UnwatchPresents(game.state.output->GetSwapchain());
   const double end = GetTimeMs();
   game.swapchain.Reset();
   std::printf("       %.0f ms\n", GetTimeMs() - end);
   // It leaves its loop at once, see its log. Then the driver takes a while for a DLSS feature that was just made, also in a terminated process.
   while (FindHelper() != 0 && GetTimeMs() - end < 10000.)
      Sleep(10);
   Report(FindHelper() == 0, "the helper ended with the swapchain", std::format("after {:.0f} ms", GetTimeMs() - end));
   std::printf(failures ? "%d failed\n" : "All passed\n", failures);
   return failures;
}
