// What AMD's swapchain shows with Core's D3D12FfxFg.cpp: a translucent UI over a known scene, which has to be blended once in the rendered and in the
// generated frames, whatever of the UI the game tags. "Run.cmd" builds and runs it. The exit code is the failure count.

#include <array>
#include <cmath>
#include <cstdio>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "../VulkanCaptureTest/GpuLock.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FfxFg.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

using namespace Luma::Effects::FG;
using Microsoft::WRL::ComPtr;

namespace {
int failures = 0;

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

// ---- Core's services ----

namespace Luma {
void Log::Write(Level level, std::string_view message)
{
   std::printf("log %d: %.*s\n", int(level), int(message.size()), message.data());
}

std::filesystem::path System::Modules::GetPath(HMODULE module)
{
   wchar_t path[MAX_PATH];
   GetModuleFileNameW(module, path, MAX_PATH);
   return path;
}

std::filesystem::path System::Paths::GetRuntimeDirectory(std::wstring_view component, std::wstring_view, std::wstring_view)
{
   return Modules::GetPath(nullptr).parent_path() / component;
}

Hooks::Scope::Guard::Guard() = default;
Hooks::Scope::Guard::~Guard() = default;

void Hooks::Scope::AddIgnoredModule(void*) {}

const Options& Effects::FG::GetOptions()
{
   static const Options options;
   return options;
}
} // namespace Luma

namespace {
constexpr UINT WIDTH = 640, HEIGHT = 360;
constexpr UINT UI_LEFT = 32, UI_RIGHT = 192, BOX_START = 256, BOX_WIDTH = 64, STEP = 8; // Of the box, in pixels per rendered frame
constexpr int FRAMES = 32, FIRST_CHECKED = 12;

using Color = std::array<float, 4>;
constexpr Color SCENE = {0.2f, 0.3f, 0.4f, 1.f}, BOX = {0.9f, 0.3f, 0.1f, 1.f};
constexpr Color UI = {0.4f, 0.25f, 0.1f, 0.5f}; // Multiplied by its alpha

constexpr Color BlendUi(const Color& under)
{
   Color result = {0.f, 0.f, 0.f, 1.f};
   for (size_t i = 0; i < 3; i++)
      result[i] = UI[i] + under[i] * (1.f - UI[3]);
   return result;
}

constexpr Color ONCE = BlendUi(SCENE), TWICE = BlendUi(ONCE);

// ---- What reaches the screen ----

struct Shown
{
   Color ui = {}, scene = {};
   float box = -1.f; // Its middle
};

struct Recorder
{
   static constexpr UINT PITCH = (WIDTH * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) / D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;

   ComPtr<ID3D12CommandQueue> queue; // The real swapchain's
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   ComPtr<ID3D12Fence> fence;
   ComPtr<ID3D12Resource> readback;
   const uint32_t* row = nullptr;
   bool hdr = false;
   uint64_t value = 0;
   std::mutex mutex; // Of `shown`
   std::vector<Shown> shown;

   void Create(ID3D12CommandQueue* of)
   {
      queue = of;
      ComPtr<ID3D12Device> device;
      queue->GetDevice(IID_PPV_ARGS(&device));
      const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = PITCH, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {.Count = 1}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
      void* mapped = nullptr;
      Require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))) && SUCCEEDED(readback->Map(0, nullptr, &mapped)) &&
            SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
            SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) && SUCCEEDED(list->Close()) &&
            SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))),
         "the recorder");
      row = static_cast<const uint32_t*>(mapped);
   }

   Color Get(UINT x) const
   {
      const uint32_t pixel = row[x];
      return hdr ? Color{float(pixel & 1023) / 1023.f, float(pixel >> 10 & 1023) / 1023.f, float(pixel >> 20 & 1023) / 1023.f, 1.f}
                 : Color{float(pixel & 255) / 255.f, float(pixel >> 8 & 255) / 255.f, float(pixel >> 16 & 255) / 255.f, 1.f};
   }

   // On AMD's thread: the middle row of what it's about to show
   void Record(IDXGISwapChain4* swapchain)
   {
      ComPtr<ID3D12Resource> buffer;
      if (FAILED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer))) || FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)))
         return;
      D3D12_RESOURCE_BARRIER barrier = {.Transition = {buffer.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE}};
      list->ResourceBarrier(1, &barrier);
      const D3D12_TEXTURE_COPY_LOCATION target = {readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = {0, {buffer->GetDesc().Format, WIDTH, 1, 1, PITCH}}}};
      const D3D12_TEXTURE_COPY_LOCATION source = {buffer.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
      const D3D12_BOX box = {0, HEIGHT / 2, 0, WIDTH, HEIGHT / 2 + 1, 1};
      list->CopyTextureRegion(&target, 0, 0, 0, &source, &box);
      std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      list->ResourceBarrier(1, &barrier);
      list->Close();
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      queue->Signal(fence.Get(), ++value);
      fence->SetEventOnCompletion(value, nullptr);
      Shown frame = {.ui = Get((UI_LEFT + UI_RIGHT) / 2), .scene = Get((UI_RIGHT + BOX_START) / 2)};
      float sum = 0.f, weight = 0.f;
      for (UINT x = UI_RIGHT + STEP; x < WIDTH; x++)
      {
         const Color color = Get(x);
         const float red = std::max(0.f, color[0] - color[2]); // The scene has more blue
         sum += red * float(x);
         weight += red;
      }
      if (weight > 0.f)
         frame.box = sum / weight;
      const std::scoped_lock lock(mutex);
      shown.push_back(frame);
   }
} recorder;

// Replaces one function of one object: DXGI's table stays as it is
template <size_t INDEX, typename Function>
struct ObjectHook
{
   static constexpr size_t FUNCTIONS = 48; // More than the interfaces have
   void* table[FUNCTIONS];
   void** real_table = nullptr;
   void*** object = nullptr;

   void Set(void* target, Function function)
   {
      object = static_cast<void***>(target);
      real_table = *object;
      std::copy_n(real_table, FUNCTIONS, table);
      table[INDEX] = reinterpret_cast<void*>(function);
      *object = table;
   }

   // Its last release calls more than the interface has
   void Reset()
   {
      if (object)
         *std::exchange(object, nullptr) = real_table;
   }

   Function GetReal() const { return reinterpret_cast<Function>(real_table[INDEX]); }
};

ObjectHook<8, HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain4*, UINT, UINT)> present_hook;
ObjectHook<15, HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**)> create_hook;

HRESULT STDMETHODCALLTYPE RecordPresent(IDXGISwapChain4* swapchain, UINT sync_interval, UINT flags)
{
   if (!(flags & DXGI_PRESENT_TEST))
      recorder.Record(swapchain);
   return present_hook.GetReal()(swapchain, sync_interval, flags);
}

// AMD's library makes the swapchain that shows the frames with it, for a queue of its own
HRESULT STDMETHODCALLTYPE WatchCreate(IDXGIFactory2* factory, IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* output, IDXGISwapChain1** swapchain)
{
   const HRESULT result = create_hook.GetReal()(factory, queue, window, desc, fullscreen, output, swapchain);
   ComPtr<ID3D12CommandQueue> present_queue;
   if (SUCCEEDED(result) && SUCCEEDED(queue->QueryInterface(IID_PPV_ARGS(&present_queue))))
   {
      recorder.Create(present_queue.Get());
      present_hook.Set(*swapchain, &RecordPresent);
   }
   return result;
}

// ---- The game ----

// What it tags of the UI, which its frame always has
struct Tags
{
   const char* name;
   bool hudless, ui;
};

struct Game
{
   static constexpr uint32_t LISTS = 4;

   enum View : UINT
   {
      BUFFER,
      HUDLESS,
      UI_IMAGE,
      DEPTH,
      MOTION,
      VIEWS,
   };

   ComPtr<IDXGIFactory4> factory;
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12CommandAllocator> allocators[LISTS];
   ComPtr<ID3D12GraphicsCommandList> list;
   ComPtr<ID3D12Fence> fence;
   ComPtr<ID3D12DescriptorHeap> heap;
   ComPtr<ID3D12Resource> targets[VIEWS];
   ComPtr<IDXGISwapChain4> swapchain;
   D3D12::FfxFg::State state;
   bool hdr = false;
   uint64_t frames = 0, frame_id = 0;

   D3D12_CPU_DESCRIPTOR_HANDLE GetView(UINT index) const { return {heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)}; }

   void CreateTarget(View view, DXGI_FORMAT format)
   {
      const D3D12_HEAP_PROPERTIES properties = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = WIDTH, .Height = HEIGHT, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {.Count = 1}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      Require(SUCCEEDED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&targets[view]))), "a target");
      device->CreateRenderTargetView(targets[view].Get(), nullptr, GetView(view));
   }

   void Create(std::string_view gpu, HWND window)
   {
      Require(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))), "DXGI");
      ComPtr<IDXGIAdapter1> adapter;
      for (UINT i = 0; !device && SUCCEEDED(factory->EnumAdapters1(i, &adapter)); i++)
      {
         DXGI_ADAPTER_DESC1 desc = {};
         adapter->GetDesc1(&desc);
         if (desc.VendorId == (gpu == "nvidia" ? 0x10DEu : 0x1002u) && SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
            std::printf("       %ls\n", desc.Description);
      }
      Require(device != nullptr, "the card's device");
      const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
      const D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = VIEWS};
      bool made = SUCCEEDED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) && SUCCEEDED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap))) &&
         SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
      for (ComPtr<ID3D12CommandAllocator>& allocator : allocators)
         made = made && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
      made = made && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))) && SUCCEEDED(list->Close());
      Require(made, "the game's objects");
      const DXGI_FORMAT format = hdr ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
      CreateTarget(HUDLESS, format);
      CreateTarget(UI_IMAGE, DXGI_FORMAT_R8G8B8A8_UNORM);
      CreateTarget(DEPTH, DXGI_FORMAT_R32_FLOAT);
      CreateTarget(MOTION, DXGI_FORMAT_R16G16_FLOAT);

      Require(D3D12::FfxFg::Load(state, device.Get()).has_value(), "AMD's library");
      const DXGI_SWAP_CHAIN_DESC1 desc = {.Width = WIDTH, .Height = HEIGHT, .Format = format, .SampleDesc = {.Count = 1}, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 3, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD};
      create_hook.Set(factory.Get(), &WatchCreate);
      auto created = D3D12::FfxFg::CreateSwapchain(state, {.factory = factory.Get(), .queue = queue.Get(), .window = window, .desc = &desc});
      create_hook.Reset();
      Require(created.has_value() && SUCCEEDED(created->As(&swapchain)) && present_hook.object, "the swapchain");
      if (hdr)
         Report(SUCCEEDED(swapchain->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)), "HDR10's color space");
   }

   // `list_of_game`: the inputs are read on the game's list, as the D3D11 proxy does it. Else after it, as at a D3D12 game's present.
   bool DrawFrame(const Tags& tags, bool generate, bool list_of_game, UINT step)
   {
      MSG message;
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
         DispatchMessageW(&message);
      Sleep(15);
      if (frames >= LISTS)
         fence->SetEventOnCompletion(frames + 1 - LISTS, nullptr);
      Require(SUCCEEDED(swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&targets[BUFFER]))), "the frame's buffer");
      device->CreateRenderTargetView(targets[BUFFER].Get(), nullptr, GetView(BUFFER));
      ID3D12CommandAllocator* const allocator = allocators[frames % LISTS].Get();
      allocator->Reset();
      list->Reset(allocator, nullptr);

      std::array<D3D12_RESOURCE_BARRIER, VIEWS> barriers;
      for (UINT i = 0; i < VIEWS; i++)
         barriers[i] = {.Transition = {targets[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET}};
      list->ResourceBarrier(VIEWS, barriers.data());
      const LONG x = LONG(BOX_START + step * STEP);
      const D3D12_RECT box = {x, HEIGHT / 4, x + LONG(BOX_WIDTH), HEIGHT * 3 / 4}, ui = {UI_LEFT, HEIGHT / 4, UI_RIGHT, HEIGHT * 3 / 4};
      constexpr float NOTHING[4] = {}, NEAR_DEPTH[4] = {0.5f}, FAR_DEPTH[4] = {0.9f}, MOVE[4] = {-float(STEP) / WIDTH};
      for (const View view : {BUFFER, HUDLESS})
      {
         list->ClearRenderTargetView(GetView(view), SCENE.data(), 0, nullptr);
         list->ClearRenderTargetView(GetView(view), BOX.data(), 1, &box);
      }
      list->ClearRenderTargetView(GetView(BUFFER), ONCE.data(), 1, &ui);
      list->ClearRenderTargetView(GetView(UI_IMAGE), NOTHING, 0, nullptr);
      list->ClearRenderTargetView(GetView(UI_IMAGE), UI.data(), 1, &ui);
      list->ClearRenderTargetView(GetView(DEPTH), FAR_DEPTH, 0, nullptr);
      list->ClearRenderTargetView(GetView(DEPTH), NEAR_DEPTH, 1, &box);
      list->ClearRenderTargetView(GetView(MOTION), NOTHING, 0, nullptr);
      list->ClearRenderTargetView(GetView(MOTION), MOVE, 1, &box);
      for (D3D12_RESOURCE_BARRIER& barrier : barriers)
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      list->ResourceBarrier(VIEWS, barriers.data());
      const auto submit = [&] {
         list->Close();
         ID3D12CommandList* const lists[] = {list.Get()};
         queue->ExecuteCommandLists(1, lists);
         queue->Signal(fence.Get(), ++frames);
      };
      if (!list_of_game)
         submit();

      D3D12::FrameInputs inputs = {
         .command_list = list_of_game ? list.Get() : nullptr,
         .depth = targets[DEPTH].Get(),
         .motion_vectors = targets[MOTION].Get(),
         .hudless = tags.hudless ? targets[HUDLESS].Get() : nullptr,
         .ui = tags.ui ? targets[UI_IMAGE].Get() : nullptr,
         .hdr = hdr,
      };
      inputs.constants.render_size = inputs.constants.output_size = {WIDTH, HEIGHT};
      inputs.constants.mvs_scale = {float(WIDTH), float(HEIGHT)};
      inputs.constants.vert_fov = 1.f;
      inputs.constants.reset = step == 0;
      const bool generates = D3D12::FfxFg::TagFrame(state, {.generate = generate}, inputs, ++frame_id);
      if (list_of_game)
         submit();
      targets[BUFFER].Reset();
      Require(SUCCEEDED(swapchain->Present(0, 0)), "a present");
      return generates;
   }

   void Check(const Tags& tags, bool generate, bool list_of_game)
   {
      const std::string name = std::format("{}{}, {}", generate ? "" : "without generated frames, ", list_of_game ? "the proxy's list" : "a list of its own", tags.name);
      bool generates = true;
      size_t first = 0;
      for (UINT i = 0; i < UINT(FRAMES); i++)
      {
         if (i == FIRST_CHECKED)
         {
            Require(D3D12::FfxFg::Suspend(state), "waiting for the presents"); // It starts again with the next frame
            const std::scoped_lock lock(recorder.mutex);
            first = recorder.shown.size();
         }
         generates &= DrawFrame(tags, generate, list_of_game, i) == generate;
      }
      Require(D3D12::FfxFg::Suspend(state), "waiting for the presents");
      const std::scoped_lock lock(recorder.mutex);
      const std::vector<Shown> shown(recorder.shown.begin() + first, recorder.shown.end());

      // A rendered frame's box is where one was drawn, a generated one's between two
      size_t counts[2] = {};
      Color worst[2] = {ONCE, ONCE};
      float worst_scene = 0.f;
      const auto get_distance = [](const Color& a, const Color& b) { return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])}); };
      for (const Shown& frame : shown)
      {
         const float steps = (frame.box - float(BOX_START) - (float(BOX_WIDTH) - 1.f) / 2.f) / float(STEP);
         const bool generated = std::abs(steps - std::round(steps)) > 0.25f;
         counts[generated]++;
         if (get_distance(frame.ui, ONCE) > get_distance(worst[generated], ONCE))
            worst[generated] = frame.ui;
         worst_scene = std::max(worst_scene, get_distance(frame.scene, SCENE));
      }
      const size_t rendered = FRAMES - FIRST_CHECKED;
      Report(generates && counts[0] >= rendered && (generate ? counts[1] >= rendered / 2 : counts[1] == 0) && worst_scene < 0.02f, name + ", the presents",
         std::format("{} rendered and {} generated, the scene is {:.3f} off", counts[0], counts[1], worst_scene));
      for (const bool generated : {false, true})
         if (counts[generated])
            Report(get_distance(worst[generated], ONCE) < 0.02f, std::format("{}, the UI of the {} frames", name, generated ? "generated" : "rendered"),
               std::format("{:.3f} {:.3f} {:.3f}, blended once {:.3f} {:.3f} {:.3f}, twice {:.3f} {:.3f} {:.3f}", worst[generated][0], worst[generated][1], worst[generated][2], ONCE[0], ONCE[1], ONCE[2], TWICE[0], TWICE[1], TWICE[2]));
   }
};
} // namespace

int main(int argc, char** argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   if (argc != 3)
      return 1;
   RequireGpuLock();
   SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
   const WNDCLASSW window_class = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = L"LumaD3D12FsrFgTest"};
   RegisterClassW(&window_class);
   const HWND window = CreateWindowExW(WS_EX_NOACTIVATE, window_class.lpszClassName, L"Luma FSR FG test", WS_POPUP, 0, 0, WIDTH, HEIGHT, nullptr, nullptr, window_class.hInstance, nullptr);
   ShowWindow(window, SW_SHOWNOACTIVATE);

   Game game;
   game.hdr = recorder.hdr = std::string_view(argv[2]) == "hdr10";
   game.Create(argv[1], window);
   constexpr Tags TAGS[] = {{"nothing tagged", false, false}, {"the HUD-less image", true, false}, {"the UI's image", false, true}, {"both images", true, true}};
   for (const bool list_of_game : {false, true})
      for (const Tags& tags : TAGS)
         game.Check(tags, true, list_of_game);
   game.Check(TAGS[3], false, false);
   std::printf("       %s\n", game.state.capabilities.version.c_str());

   present_hook.Reset();
   game.swapchain.Reset();
   Report(D3D12::FfxFg::Unload(game.state), "the end");
   std::printf(failures ? "%d failed\n" : "All passed\n", failures);
   return failures;
}
