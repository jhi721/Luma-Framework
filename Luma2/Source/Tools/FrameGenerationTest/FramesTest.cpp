// Which frame's images and camera a present gives frame generation, on every API, while the game records the next frame already: Luma's own database, device data and
// frame generation, with D3D's software devices, a Vulkan device made of nothing, and a provider that only notes what it's given. No GPU is used.
// With TEST_PACING instead: which submissions on Vulkan wait for DLSS-G's inputs, and what is as before when they can't.

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Compatibility/CompatibilityModule.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Display/D3D11/D3D12Interop.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Effects/FrameGeneration/D3D11/D3D11FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationProviders.hpp"
#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/ShaderStore.hpp"
#include "System/MonitorDisplay.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#if DEVELOPMENT
#include "Trace/Trace.hpp"
#endif

using namespace Luma;
using namespace Luma::Effects;
using Microsoft::WRL::ComPtr;
namespace Database = Resources::Database;
namespace Interop = Display::D3D11::D3D12Interop;
namespace Proxy = Display::D3D11::D3D12SwapchainProxy;
using Hooks::Vulkan::DeviceDispatch;

namespace {
constexpr uint64_t DEPTH = Database::Scene::DEPTH, MOTION_VECTORS = Database::Scene::MOTION_VECTORS, OTHER = "other"_h;
constexpr Math::uint2 FRAME_SIZE = {64, 32};
int failures = 0;

void Check(bool passed, const char* api, const char* name)
{
   std::printf("%s %s: %s\n", passed ? "  ok  " : "FAILED", api, name);
   failures += !passed;
}

void CheckResult(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   std::printf("FAILED %s (0x%08lX)\n", what, result);
   std::exit(1);
}

// What the provider got at the last present
struct
{
   FG::FrameConstants constants;
   bool has_inputs = false;
} given;

// Frame generation's part of Luma's D3D12 proxy
struct
{
   Proxy::SwapchainCreateHook create = nullptr;
   Proxy::PrePresentHook begin = nullptr;
   Proxy::PostPresentHook end = nullptr;
   Interop::Context context;
} proxy;

std::shared_ptr<DeviceDispatch> vulkan;

#if TEST_PACING
constexpr FG::Provider VULKAN_PROVIDER = FG::Provider::DlssG;
constexpr FG::Type VULKAN_TYPE = FG::Type::DlssG;
#else
constexpr FG::Provider VULKAN_PROVIDER = FG::Provider::FsrFg;
constexpr FG::Type VULKAN_TYPE = FG::Type::FsrFg;
#endif

bool is_on = true, paces = false; // The settings, the second one of Development builds
std::atomic<uint32_t> warnings = 0, unpaced_logs = 0;

// The provider's semaphore, and what its next presents do
struct
{
   std::mutex mutex;
   std::condition_variable changed;
   uint64_t value = 0; // The semaphore's
   uint64_t last = 0; // The last present's
   uint32_t waits = 0; // Of the submissions, begun
   bool generates = false;
   bool reports = true; // The semaphore
   bool asks = true; // Luma for the driver's low latency mode
   VkLatencySleepModeInfoNV sent = {}; // The last one that the driver got
   bool is_stuck = false, is_inside = false; // FrameStarts' thread, in its wait
   std::function<void()> during_present;
   uint32_t renewed = 0; // How often the low latency mode was sent again
} reads;

template <typename Handle>
Handle ToHandle(uint64_t value)
{
   return (Handle)value;
}

ComPtr<IDXGIFactory4> CreateFactory()
{
   ComPtr<IDXGIFactory4> factory;
   CheckResult(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
   return factory;
}

ComPtr<ID3D12Device> CreateDevice12()
{
   ComPtr<IDXGIAdapter> adapter;
   ComPtr<ID3D12Device> device;
   CheckResult(CreateFactory()->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
   CheckResult(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
   return device;
}

ComPtr<ID3D12CommandQueue> CreateQueue(ID3D12Device* device)
{
   const D3D12_COMMAND_QUEUE_DESC desc = {};
   ComPtr<ID3D12CommandQueue> queue;
   CheckResult(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
   return queue;
}

// Without a window
constexpr DXGI_SWAP_CHAIN_DESC1 SWAPCHAIN = {.Width = FRAME_SIZE.x, .Height = FRAME_SIZE.y, .Format = DXGI_FORMAT_R10G10B10A2_UNORM, .SampleDesc = {1, 0}, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD};
const HWND WINDOW = ToHandle<HWND>(1);
} // namespace

// ---- Core's services ----

namespace Luma {
void Log::Write(Level level, std::string_view message)
{
   unpaced_logs += message.contains("the driver's low latency alone");
   if (level == Level::Info)
      return;
   warnings++;
   std::printf("log: %.*s\n", int(message.size()), message.data());
}

bool Settings::IsEnabled() { return true; }

std::optional<Settings::Value> Settings::GetValue(std::string_view key)
{
   if (key == FG::Keys::FG_ENABLED.key)
      return is_on;
#if DEVELOPMENT
   if (key == FG::Keys::FG_PACE_BY_INPUTS.key)
      return paces;
#endif
   return key == FG::Keys::FG_PROVIDER.key ? std::optional<Value>(int32_t(VULKAN_PROVIDER)) : std::nullopt;
}

bool Game::Registry::HasSupportedApi(ApiSet) { return false; }

bool Compatibility::HasNativeFg() { return false; }

uint32_t System::Display::GetRefreshRate(HWND) { return 0; }

const SR::Options& SR::GetOptions()
{
   static const Options OPTIONS;
   return OPTIONS;
}

LowLatency::Mode LowLatency::GetMode() { return Mode::On; }

#if DEVELOPMENT
void Trace::RegisterValue(std::string_view, double (*)()) {}
#endif

std::shared_ptr<Shaders::Store> Shaders::GetStore(Device) { return nullptr; }

uint64_t Shaders::GetFrame() { return 0; }

void Shaders::D3D11::Release(Published&) {}

Tracking::Vulkan::CommandBuffer* Tracking::Vulkan::FindCommandBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   return dispatch.objects->command_buffers.Find(command_buffer).get();
}

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}

const void* DeviceProxy::GetDeviceKey(Device device) { return GetRawDeviceKey(device); }

std::shared_ptr<Vulkan::DeviceDispatch> Vulkan::FindDevice(const void*) { return vulkan; }

const Vulkan::DeviceDispatch* Vulkan::FindDeviceCached(const void*) { return vulkan.get(); }

uint32_t Vulkan::FindQueueFamily(VkQueue) { return 0; }

std::shared_ptr<Vulkan::InstanceDispatch> Vulkan::FindInstance(const void*) { return nullptr; }
} // namespace Hooks

namespace Resources {
void LumaCBuffers::BumpSettingsStamp() {}

const Pool::Options& Pool::GetOptions()
{
   static const Options options = {.idle_evict_frames = 0};
   return options;
}

namespace Mirrors {
bool IsSwapping() { return false; }

ID3D11Resource* FindMirror(ID3D11Resource*) { return nullptr; }

ID3D12Resource* FindMirror(ID3D12Resource*) { return nullptr; }

DXGI_FORMAT FindBufferFormat(ID3D11Resource*) { return DXGI_FORMAT_UNKNOWN; }
} // namespace Mirrors
} // namespace Resources

// ---- The provider, and what carries D3D11's inputs to it ----

namespace Effects::FG::D3D12::Providers {
std::optional<Capabilities> Load(FsrProvider&, ID3D12Device*) { return Capabilities(); }

SwapchainResult CreateSwapchain(FsrProvider&, const SwapchainRequest& request)
{
   ComPtr<IDXGISwapChain1> swapchain;
   CheckResult(request.factory->CreateSwapChainForComposition(request.queue, request.desc, nullptr, &swapchain), "CreateSwapChainForComposition");
   return swapchain;
}

bool BeginFrame(FsrProvider&, const FrameRequest& frame)
{
   given = {frame.inputs.constants, frame.inputs.depth && frame.inputs.motion_vectors};
   return frame.config.generate;
}

PresentResult EndFrame(FsrProvider&, uint64_t) { return {}; }

bool Suspend(FsrProvider&) { return true; }

bool Unload(FsrProvider&) { return true; }

const Capabilities& GetCapabilities(const FsrProvider&)
{
   static const Capabilities CAPABILITIES;
   return CAPABILITIES;
}
} // namespace Effects::FG::D3D12::Providers

void Proxy::SetSwapchainCreateHook(SwapchainCreateHook hook) { proxy.create = hook; }

void Proxy::SetPresentHooks(PrePresentHook pre_hook, PostPresentHook post_hook)
{
   proxy.begin = pre_hook;
   proxy.end = post_hook;
}

void Proxy::SetLifetimeHooks(SuspendHook, ReleaseHook) {}

Interop::Context* Interop::GetOrCreate(ID3D11Device*) { return &proxy.context; }

Interop::Context* Interop::Find(ID3D11Device*) { return &proxy.context; }

bool Interop::Init(Context&, ID3D11Device*, IDXGIAdapter*) { return true; }

bool Interop::UpdateSharedTextureFrom(Context&, SharedTexture&, ID3D11Resource*, bool, bool) { return false; }

bool Interop::CopyInput(Context& context, TextureSlot slot, ID3D11DeviceContext*, ID3D11Resource* source)
{
   if (!source)
      return false;
   ComPtr<ID3D12Resource>& shared = context.textures[size_t(slot)].resource_12;
   if (!shared)
   {
      const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = FRAME_SIZE.x, .Height = FRAME_SIZE.y, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R16_FLOAT, .SampleDesc = {1, 0}};
      CheckResult(context.device_12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&shared)), "CreateCommittedResource");
   }
   return true;
}
} // namespace Luma

namespace {
struct VulkanProvider final : FG::Vulkan::Provider
{
   bool has_mode = false; // Streamline sent one
   FG::Capabilities capabilities;

   FG::Type GetType() const override { return VULKAN_TYPE; }

   std::string FindStartObstacle(uint32_t) const override { return {}; }

   std::span<const std::string_view> GetRefusedExtensions() const override { return {}; }

   std::optional<FG::LowLatencyType> GetLowLatency() const override { return VULKAN_TYPE == FG::Type::DlssG ? std::optional(FG::LowLatencyType::Reflex) : std::nullopt; }

   const FG::Capabilities& GetCapabilities() const override { return capabilities; }

   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch&) override { return {}; }

   void OnCreateDevice(const DeviceDispatch&, std::span<const Hooks::Vulkan::AddedQueues>) override {}

   std::expected<VkSwapchainKHR, std::string> CreateSwapchain(const VkSwapchainCreateInfoKHR&, HWND) override { return ToHandle<VkSwapchainKHR>(1001); }

   void DestroySwapchain() override {}

   VkResult GetImages(uint32_t*, VkImage*) override { return VK_SUCCESS; }

   VkResult Acquire(uint64_t, VkSemaphore, VkFence, uint32_t*) override { return VK_SUCCESS; }

   VkResult Present(VkQueue, const VkPresentInfoKHR&) override
   {
      if (reads.during_present)
         reads.during_present();
      return VK_SUCCESS;
   }

   void SetHdrMetadata(const VkHdrMetadataEXT&) override {}

   VkResult WaitIdle() override { return VK_SUCCESS; }

   bool BeginFrame(const FG::Vulkan::FrameRequest& frame) override
   {
      given = {frame.inputs.constants, frame.inputs.depth && frame.inputs.motion_vectors};
      reads.renewed += frame.renews_low_latency;
      if (reads.asks && (frame.renews_low_latency || !has_mode))
      {
         constexpr VkLatencySleepModeInfoNV WANTED = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, .lowLatencyMode = VK_TRUE, .lowLatencyBoost = VK_TRUE, .minimumIntervalUs = 5};
         FG::Vulkan::SetDriverSleepMode(*vulkan, VK_NULL_HANDLE, &WANTED);
         has_mode = true;
      }
      return frame.config.generate;
   }

   FG::Vulkan::PresentResult EndFrame(uint64_t) override
   {
      if (!reads.generates)
         return {.generating = false};
      if (!reads.reports)
         return {};
      return {.inputs_ready = ToHandle<VkSemaphore>(31), .inputs_value = ++reads.last};
   }

   bool TurnOff() override { return true; }
};

// ---- The games ----

struct D3D11Game
{
   using Resource = ID3D11Resource;
   static constexpr const char* NAME = "D3D11";

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> immediate;
   ComPtr<ID3D12CommandQueue> queue; // The proxy's
   ComPtr<IDXGISwapChain1> swapchain;
   DeviceData* data = nullptr;

   // A deferred context, then the command list of what it recorded
   struct List
   {
      ComPtr<ID3D11DeviceContext> context;
      ComPtr<ID3D11CommandList> finished;
   };

   D3D11Game()
   {
      CheckResult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &immediate), "D3D11CreateDevice");
      data = Devices::Create(device.Get());
      Resources::Allocator::D3D11::CreateDeviceObjects(device.Get());
      Database::CreateDeviceObjects(device.Get());
      FG::CreateDeviceObjects(device.Get());
      proxy.context.device_12 = CreateDevice12();
      proxy.context.initialized = true;
      queue = CreateQueue(proxy.context.device_12.Get());
      auto created = proxy.create(device.Get(), CreateFactory().Get(), queue.Get(), WINDOW, &SWAPCHAIN);
      CheckResult(created.error_or(S_OK), "the proxy's swapchain");
      swapchain = *created;
   }

   ~D3D11Game()
   {
      FG::ReleaseDeviceObjects(device.Get());
      proxy = {};
      Database::ReleaseDeviceObjects(device.Get());
      Resources::Allocator::D3D11::ReleaseDeviceObjects(device.Get());
      Devices::Destroy(device.Get());
   }

   ID3D11Resource* GetTexture(uint64_t name)
   {
      return Database::GetTexture(device.Get(), name, FRAME_SIZE.x, FRAME_SIZE.y, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET)->resource.Get();
   }

   List AddList()
   {
      List list;
      CheckResult(device->CreateDeferredContext(0, &list.context), "CreateDeferredContext");
      return list;
   }

   void Begin(List& list) { list.finished.Reset(); }

   void Tag(List& list, uint64_t name, Database::Tag tag = Database::Tag::Reference) { Database::TagResource(list.context.Get(), name, tag); }

   void Tag(List& list, uint64_t name, ID3D11Resource* resource) { Database::TagResource(list.context.Get(), name, resource); }

   void End(List& list)
   {
      CheckResult(list.context->FinishCommandList(FALSE, &list.finished), "FinishCommandList");
      Database::D3D11::FinishListTags(list.context.Get(), list.finished.Get());
   }

   void Execute(List& list)
   {
      if (!list.finished)
         End(list);
      Database::D3D11::ExecuteListTags(immediate.Get(), list.finished.Get());
      immediate->ExecuteCommandList(list.finished.Get(), FALSE);
   }

   // In the order of Luma's handlers
   void Present()
   {
      FG::UpdateAtPresent(device.Get(), immediate.Get(), true, false);
      data->AdvanceFrame();
      Database::ClearFrameTags(device.Get());
      proxy.begin(device.Get(), queue.Get(), swapchain.Get(), nullptr, false);
      CheckResult(proxy.end(device.Get(), queue.Get(), swapchain.Get()), "the proxy's present");
   }

   ID3D11Resource* FindSubmitted(uint64_t name) { return Database::D3D11::FindSubmitted(device.Get(), name).resource.Get(); }

   void TestOwn()
   {
      ID3D11Resource* const depth = GetTexture(DEPTH);
      Database::TagResource(immediate.Get(), DEPTH);
      Check(FindSubmitted(DEPTH) == depth, NAME, "one of the immediate context is there at once");
      Database::ClearFrameTags(device.Get());
      Check(!FindSubmitted(DEPTH) && !Database::FindResource(device.Get(), DEPTH).tagged, NAME, "and gone after the present");

      List inner = AddList(), outer = AddList();
      Tag(inner, DEPTH);
      End(inner);
      Database::D3D11::ExecuteListTags(outer.context.Get(), inner.finished.Get());
      outer.context->ExecuteCommandList(inner.finished.Get(), FALSE);
      Database::ClearFrameTags(device.Get());
      Execute(outer);
      Check(FindSubmitted(DEPTH) == depth, NAME, "a list's go with the deferred context that executes it");
      Database::ClearFrameTags(device.Get());
      Check(!FindSubmitted(DEPTH) && !Database::FindResource(device.Get(), DEPTH).tagged, NAME, "and end with its frame");
   }
};

struct D3D12Game
{
   using Resource = ID3D12Resource;
   static constexpr const char* NAME = "D3D12";

   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12Fence> fence;
   ComPtr<IDXGISwapChain1> swapchain;
   DeviceData* data = nullptr;
   UINT64 value = 0;

   struct List
   {
      ComPtr<ID3D12CommandAllocator> allocator;
      ComPtr<ID3D12GraphicsCommandList> list;
      bool closed = false;
   };

   D3D12Game()
   {
      device = CreateDevice12();
      queue = CreateQueue(device.Get());
      CheckResult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
      data = Devices::Create(device.Get());
      Resources::Allocator::D3D12::CreateDeviceObjects(device.Get());
      Database::CreateDeviceObjects(device.Get());
      FG::CreateDeviceObjects(device.Get());
      auto created = FG::D3D12::CreateSwapchain({.factory = CreateFactory().Get(), .queue = queue.Get(), .window = WINDOW, .desc = &SWAPCHAIN});
      CheckResult(created.error_or(S_OK), "the swapchain");
      swapchain = *created;
   }

   ~D3D12Game()
   {
      FG::ReleaseDeviceObjects(device.Get());
      Database::ReleaseDeviceObjects(device.Get());
      Resources::Allocator::D3D12::ReleaseDeviceObjects(device.Get());
      Devices::Destroy(device.Get());
   }

   ID3D12Resource* GetTexture(uint64_t name)
   {
      return Database::GetTexture(device.Get(), name, FRAME_SIZE.x, FRAME_SIZE.y, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)->resource.Get();
   }

   List AddList()
   {
      List list;
      CheckResult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&list.allocator)), "CreateCommandAllocator");
      CheckResult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, list.allocator.Get(), nullptr, IID_PPV_ARGS(&list.list)), "CreateCommandList");
      return list;
   }

   void Begin(List& list)
   {
      if (!list.closed)
         CheckResult(list.list->Close(), "Close");
      list.closed = false;
      CheckResult(list.allocator->Reset(), "Reset (allocator)");
      Database::D3D12::ForgetList(list.list.Get());
      Database::D3D12::ForgetListTags(list.list.Get());
      CheckResult(list.list->Reset(list.allocator.Get(), nullptr), "Reset");
   }

   void Tag(List& list, uint64_t name, Database::Tag tag = Database::Tag::Reference) { Database::TagResource(list.list.Get(), name, tag); }

   void Tag(List& list, uint64_t name, ID3D12Resource* resource)
   {
      Database::TagResource(list.list.Get(), name, resource, D3D12_RESOURCE_STATE_COMMON);
   }

   void Execute(List& list)
   {
      if (!list.closed)
         CheckResult(list.list->Close(), "Close");
      list.closed = true;
      ID3D12CommandList* const lists[] = {list.list.Get()};
      queue->ExecuteCommandLists(1, lists);
      Database::D3D12::ExecuteListTags(1, lists);
      CheckResult(queue->Signal(fence.Get(), ++value), "Signal");
      CheckResult(fence->SetEventOnCompletion(value, nullptr), "SetEventOnCompletion");
   }

   void Present()
   {
      FG::UpdateAtPresent(queue.Get(), swapchain.Get());
      data->AdvanceFrame();
      Database::ClearFrameTags(device.Get());
      FG::D3D12::BeginPresent(queue.Get(), swapchain.Get(), false);
      CheckResult(FG::D3D12::EndPresent(queue.Get(), swapchain.Get()), "EndPresent");
   }

   ID3D12Resource* FindSubmitted(uint64_t name) { return Database::D3D12::FindSubmitted(device.Get(), name).resource.Get(); }

   void TestOwn()
   {
      List cleared = AddList();
      Tag(cleared, DEPTH);
      Database::D3D12::ForgetList(cleared.list.Get()); // As ClearState does
      Execute(cleared);
      Check(FindSubmitted(DEPTH) == GetTexture(DEPTH), NAME, "a list whose state is cleared keeps what it tagged");
      Database::ClearFrameTags(device.Get());
      Begin(cleared);
      Execute(cleared);
      Check(!FindSubmitted(DEPTH), NAME, "one that is recorded again doesn't");
      Begin(cleared);
      Tag(cleared, DEPTH);
      Execute(cleared);
      Resources::Allocator::D3D12::SetState(device.Get(), DEPTH, D3D12_RESOURCE_STATE_RENDER_TARGET);
      data->SetRenderResolution({FRAME_SIZE.x / 2, FRAME_SIZE.y / 2});
      const Database::D3D12::EntryResource kept = Database::D3D12::FindSubmitted(device.Get(), DEPTH);
      Check(kept.resource && kept.state == D3D12_RESOURCE_STATE_RENDER_TARGET, NAME, "a render size set before the present leaves it in the state it's in");
      Database::ClearFrameTags(device.Get());
      GetTexture(DEPTH);
      Begin(cleared);
      Tag(cleared, DEPTH);
      Resources::Allocator::D3D12::SetState(device.Get(), DEPTH, D3D12_RESOURCE_STATE_RENDER_TARGET);
      data->SetRenderResolution(FRAME_SIZE);
      Execute(cleared);
      const Database::D3D12::EntryResource late = Database::D3D12::FindSubmitted(device.Get(), DEPTH);
      Check(late.resource && late.state == D3D12_RESOURCE_STATE_RENDER_TARGET, NAME, "and one set before the list is submitted");
      Database::ClearFrameTags(device.Get());

      List list = AddList();
      const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = GetTexture(OTHER)->GetDesc();
      ComPtr<ID3D12Resource> game;
      CheckResult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&game)), "CreateCommittedResource");
      Tag(list, DEPTH, game.Get());
      Execute(list);
      Check(Database::FindResource(device.Get(), DEPTH).reference && !FindSubmitted(DEPTH), NAME, "the game's own resource isn't there at the present: its state is unknown");
      Database::ClearFrameTags(device.Get());
      game->AddRef();
      Check(game->Release() == 1, NAME, "and nothing keeps it after that");
   }
};

// The database's tags themselves are in VulkanSrTest's TestTags
struct VulkanGame
{
   static constexpr const char* NAME = "Vulkan";
   static inline const VkQueue QUEUE = ToHandle<VkQueue>(51), OTHER_QUEUE = ToHandle<VkQueue>(52);
   using List = VkCommandBuffer;

   DeviceData* data = nullptr;
   std::shared_ptr<int> object = std::make_shared<int>();
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   uint64_t last_handle = 100;

   VulkanGame()
   {
      vulkan = std::make_shared<DeviceDispatch>();
      vulkan->device = ToHandle<VkDevice>(11);
      vulkan->graphics_queue_family = 0;
      vulkan->objects = std::make_shared<Tracking::Vulkan::Objects>();
      vulkan->create_swapchain = [](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR*) { return VK_ERROR_UNKNOWN; };
      vulkan->destroy_swapchain = [](VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*) {};
      Hooks::Vulkan::DeviceFunctions& functions = vulkan->functions;
      functions.QueueWaitIdle = [](VkQueue) { return VK_SUCCESS; };
      functions.CreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* fence) {
         *fence = ToHandle<VkFence>(21);
         return VK_SUCCESS;
      };
      functions.DestroyFence = [](VkDevice, VkFence, const VkAllocationCallbacks*) {};
      functions.GetFenceStatus = [](VkDevice, VkFence) { return VK_SUCCESS; };
      functions.ResetFences = [](VkDevice, uint32_t, const VkFence*) { return VK_SUCCESS; };
      functions.WaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) { return VK_SUCCESS; };
      functions.QueueSubmit = [](VkQueue, uint32_t, const VkSubmitInfo*, VkFence) { return VK_SUCCESS; };
      functions.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t* value) {
         std::scoped_lock lock(reads.mutex);
         *value = reads.value;
         return VK_SUCCESS;
      };
      functions.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo* info, uint64_t timeout_ns) {
         std::unique_lock lock(reads.mutex);
         if (timeout_ns >= 1'000'000'000) // Not FrameStarts' thread
         {
            reads.waits++;
            reads.changed.notify_all();
         }
         else if (reads.is_stuck)
         {
            reads.is_inside = true;
            reads.changed.notify_all();
            reads.changed.wait_for(lock, std::chrono::seconds(1), [] { return !reads.is_stuck; });
            reads.is_inside = false;
            return VK_TIMEOUT;
         }
         return reads.changed.wait_for(lock, std::chrono::nanoseconds(timeout_ns), [&] { return reads.value >= info->pValues[0]; }) ? VK_SUCCESS : VK_TIMEOUT;
      };
      functions.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore*) { return VK_ERROR_OUT_OF_HOST_MEMORY; };
      functions.DestroySemaphore = [](VkDevice, VkSemaphore, const VkAllocationCallbacks*) {};
      functions.SetLatencySleepModeNV = [](VkDevice, VkSwapchainKHR, const VkLatencySleepModeInfoNV* info) {
         reads.sent = *info;
         return VK_SUCCESS;
      };
      data = Devices::Create(vulkan->device);
      Database::Vulkan::OnCreateDevice(vulkan->device);
      FG::Vulkan::DevicePlan plan;
      plan.provider = std::make_unique<VulkanProvider>();
      FG::Vulkan::OnCreateDevice(vulkan->device, std::move(plan), {});
      const VkSwapchainCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .imageFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32, .imageExtent = {FRAME_SIZE.x, FRAME_SIZE.y}};
      swapchain = FG::Vulkan::CreateSwapchain(*vulkan, info, WINDOW);
   }

   ~VulkanGame()
   {
      FG::Vulkan::OnDestroyDevice(*vulkan);
      Database::Vulkan::OnDestroyDevice(*vulkan);
      Devices::Destroy(vulkan->device);
      vulkan.reset();
   }

   void GetTexture(uint64_t) {}

   VkImage FindSubmitted(uint64_t name) { return Database::Vulkan::FindSubmitted(vulkan->device, name).image; }

   List AddList()
   {
      auto added = std::make_shared<Tracking::Vulkan::CommandBuffer>();
      added->handle = ToHandle<VkCommandBuffer>(++last_handle);
      const VkCommandBuffer handle = added->handle;
      vulkan->objects->command_buffers.Add(handle, std::move(added));
      return handle;
   }

   void Begin(List list) { Tracking::Vulkan::FindCommandBuffer(*vulkan, list)->ReleaseKept(); }

   void Tag(List list, uint64_t name) { Tag(list, name, object); }

   void Tag(List list, uint64_t name, const std::shared_ptr<int>& object)
   {
      Database::Vulkan::Image image;
      image.image = ToHandle<VkImage>(name);
      image.object = {object, reinterpret_cast<const Resources::Allocator::Vulkan::Image*>(object.get())};
      Database::TagResource(list, name, image);
   }

   void Execute(List list) { Database::Vulkan::OnSubmit(*vulkan, VK_NULL_HANDLE, {&list, 1}); }

   void Present()
   {
      FG::Vulkan::UpdateAtPresent(*vulkan, {&swapchain, 1});
      data->AdvanceFrame();
      Database::ClearFrameTags(vulkan->device);
      const uint32_t image = 0;
      const VkPresentInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &image};
      vulkan->queue_present(QUEUE, &info);
   }
};

// ---- Tests ----

template <typename Game>
void TestTags()
{
   Game game;
   const auto check = [](bool passed, const char* name) { Check(passed, Game::NAME, name); };
   const auto is_tagged = [&] { return Database::FindResource(game.device.Get(), DEPTH).tagged; };
   const auto find = [&] { return game.FindSubmitted(DEPTH); };
   const auto present = [&] { Database::ClearFrameTags(game.device.Get()); };
   auto* const depth = game.GetTexture(DEPTH);
   auto* const other = game.GetTexture(OTHER);
   auto first = game.AddList(), second = game.AddList();

   game.Tag(first, DEPTH);
   check(is_tagged() && !find(), "the frame's shaders read one at once, a present only once it's submitted");
   game.Execute(first);
   check(is_tagged() && find() == depth, "a submitted one is there at the present");
   present();
   check(!is_tagged() && !find(), "and gone after it");

   game.Begin(first);
   game.Tag(first, DEPTH);
   game.Execute(first);
   game.Tag(second, DEPTH, other); // The next frame's, before this one is presented
   check(find() == depth, "a present has its own frame's, not the one the next frame recorded since");
   present();
   check(!find() && Database::FindResource(game.device.Get(), DEPTH).resource.Get() == other, "the next frame's shaders still read theirs after it");
   game.Execute(second);
   present();
   check(!is_tagged() && !find(), "and it's gone after its own present");

   game.Begin(first);
   game.Begin(second);
   game.Tag(first, DEPTH, Database::Tag::Copy);
   check(is_tagged() && !find(), "a copy is the frame's shaders' at once too");
   present();
   check(is_tagged(), "and the next frame's after a present");
   game.Execute(first);
   auto* const copy = find();
   check(copy && copy != depth && copy != other, "and there at its own");
   present();
   check(!is_tagged() && !find(), "and gone after that");

   game.Begin(first);
   game.Tag(first, DEPTH);
   game.Execute(first);
   game.Begin(first); // Recorded again before the present, as soon as the GPU is done
   check(find() == depth, "one is there though its list was recorded again before the present");
   present();
   check(!is_tagged() && !find(), "and gone after it");

   game.Tag(second, DEPTH);
   present();
   check(is_tagged(), "one that didn't run yet stays");
   second = {};
   present();
   check(!is_tagged() && !find(), "until its list is gone");
   game.TestOwn();
}

// The jitter tells the cameras apart
Camera MakeCamera(float jitter, bool cut = false)
{
   return {.jitter_pixels = {jitter, -jitter}, .vert_fov = 1.f, .camera_cut = cut};
}

template <typename Game>
void TestCamera()
{
   Game game;
   const auto check = [](bool passed, const char* name) { Check(passed, Game::NAME, name); };
   const auto has = [](float jitter, bool cut) { return given.constants.jitter_x == jitter && given.constants.jitter_y == -jitter && given.constants.reset == cut; };
   const auto get_time = [&] { return game.data->GetFrameInfo().timing.time_delta; };
   const auto tag = [&](auto& list) {
      game.Tag(list, DEPTH);
      game.Tag(list, MOTION_VECTORS);
   };
   game.data->SetOutputResolution(FRAME_SIZE);
   game.GetTexture(DEPTH);
   game.GetTexture(MOTION_VECTORS);
   auto first = game.AddList(), second = game.AddList();
   game.data->SetCamera(MakeCamera(0.125f));
   game.Present();
   check(!given.has_inputs && has(0.125f, false), "without images the camera is the device's");
   Sleep(2);
   game.Present();

   game.data->SetCamera(MakeCamera(0.25f));
   tag(first);
   game.Execute(first);
   const float first_time = get_time();
   // The next frame's, before this one is presented
   Sleep(10);
   game.data->SetCamera(MakeCamera(0.5f, true));
   tag(second);
   const uint64_t index = game.data->GetFrameInfo().timing.frame_index;
   game.Present();
   check(given.has_inputs, "a present has its frame's images while the next one is recorded");
   check(has(0.25f, false), "and that frame's camera, not the next one's, nor its reset");
   check(given.constants.time_delta == first_time && given.constants.frame_index == index, "with its frame time and the present's number");

   const float second_time = first_time, live_time = get_time();
   game.Execute(second);
   game.Present();
   check(given.has_inputs && has(0.5f, true), "the next frame has its own then, with the reset that the present before it took from the device");
   check(second_time != live_time && given.constants.time_delta == second_time, "and the frame time it was recorded with");
   check(given.constants.frame_index == index + 1, "the number is the present's still");
   game.Present();
   check(!given.has_inputs && has(0.5f, false), "one without images has the device's camera again");

   game.Begin(second);
   tag(second);
   game.Present();
   check(!given.has_inputs, "a present has no images of a frame that is only recorded");
   game.Execute(second);
   game.Present();
   check(given.has_inputs, "they are there at its own");

   game.Begin(first);
   tag(first);
   game.Execute(first);
   game.data->SetRenderResolution({FRAME_SIZE.x / 2, FRAME_SIZE.y / 2});
   game.Present();
   check(given.constants.render_size == FRAME_SIZE && has(0.5f, false), "a render size set for the next frame leaves this one's, and its jitter");
   check(given.has_inputs, "and its images");

   game.GetTexture(DEPTH);
   game.GetTexture(MOTION_VECTORS);
   game.Begin(first);
   tag(first);
   game.Execute(first);
   check(game.FindSubmitted(DEPTH), "those of the new size are there");
   game.data->SetOutputResolution({FRAME_SIZE.x * 2, FRAME_SIZE.y * 2});
   game.Present();
   check(!given.has_inputs, "a resized swapchain has none of the frame before it");
}

// Some D3D11 games tag what the camera is set after, on the immediate context, which has no list to tell the frame by
void TestImmediateCamera()
{
   D3D11Game game;
   const auto check = [](bool passed, const char* name) { Check(passed, "D3D11, at once", name); };
   const auto tag = [&] {
      Database::TagResource(game.immediate.Get(), DEPTH);
      Database::TagResource(game.immediate.Get(), MOTION_VECTORS);
   };
   const auto set_on_another_thread = [&](float jitter) { std::thread([&] { game.data->SetCamera(MakeCamera(jitter)); }).join(); };
   game.data->SetOutputResolution(FRAME_SIZE);
   game.GetTexture(DEPTH);
   game.GetTexture(MOTION_VECTORS);
   game.data->SetCamera(MakeCamera(0.125f));
   tag();
   game.data->SetCamera(MakeCamera(0.25f, true));
   set_on_another_thread(0.5f);
   game.Present();
   check(given.has_inputs && given.constants.jitter_x == 0.25f && given.constants.reset, "a camera set after the tags by their thread is the frame's, another thread's is the next one's");
   tag();
   const Camera camera = MakeCamera(0.0625f);
   game.data->SetRenderResolution(FRAME_SIZE, &camera);
   game.Present();
   check(given.constants.jitter_x == 0.0625f && !given.constants.reset, "also one that comes with the render size");
   game.data->SetCamera(MakeCamera(0.375f));
   game.Present();
   check(!given.has_inputs && given.constants.jitter_x == 0.375f, "and none stays after its present");
}

#if TEST_PACING
// As the handler of the game's submissions
void Submit(VulkanGame& game, VkQueue queue, VkCommandBuffer list)
{
   if (FG::Vulkan::WaitsForWrites(*vulkan))
      FG::Vulkan::WaitBeforeWrites(*vulkan, {&list, 1});
   else
      FG::Vulkan::WaitBeforeSubmit(*vulkan, queue);
   game.Execute(list);
}

void SetRead(uint64_t value)
{
   std::scoped_lock lock(reads.mutex);
   reads.value = value;
   reads.changed.notify_all();
}

// The submission waits for the last present's read, and ends with it
bool WaitsForRead(VulkanGame& game, VkQueue queue, VkCommandBuffer list)
{
   const uint32_t waits = reads.waits;
   std::atomic<bool> is_done = false;
   std::thread thread([&] {
      Submit(game, queue, list);
      is_done = true;
      reads.changed.notify_all();
   });
   bool waited = false;
   {
      std::unique_lock lock(reads.mutex);
      reads.changed.wait_for(lock, std::chrono::seconds(1), [&] { return reads.waits != waits || is_done; });
      waited = reads.waits == waits + 1 && !is_done;
   }
   SetRead(reads.last);
   thread.join();
   return waited;
}

void StartReads(bool reports, bool asks)
{
   reads.generates = true;
   reads.reports = reports;
   reads.asks = asks;
   reads.sent = {};
   reads.renewed = 0;
   unpaced_logs = 0;
}

bool IsSleepOff()
{
   return !reads.sent.lowLatencyMode && !reads.sent.lowLatencyBoost && reads.sent.minimumIntervalUs == 0;
}

bool RunsAtOnce(VulkanGame& game, VkQueue queue, VkCommandBuffer list)
{
   const uint32_t waits = reads.waits;
   Submit(game, queue, list);
   return reads.waits == waits;
}

void TestPacing()
{
   VulkanGame game;
   const auto check = [](bool passed, const char* name) { Check(passed, "Vulkan, paced by the inputs' reads", name); };
   game.data->SetOutputResolution(FRAME_SIZE);
   const VkCommandBuffer writes = game.AddList(), draws = game.AddList(), references = game.AddList(), secondary = game.AddList(), primary = game.AddList(), unknown = ToHandle<VkCommandBuffer>(9);
   game.Tag(writes, DEPTH);
   game.Tag(writes, MOTION_VECTORS);
   Database::Vulkan::Reference(draws, std::make_shared<int>());
   Database::Vulkan::Reference(references, game.object);
   Database::Vulkan::Reference(secondary, game.object);
   Database::Vulkan::OnExecuteCommands(*vulkan, primary, {&secondary, 1}); // With the setting off
   StartReads(true, true);
   // Everything before the present is read, its own inputs aren't
   const auto present = [&] {
      game.Execute(writes);
      SetRead(reads.last);
      game.Present();
   };

   present();
   check(RunsAtOnce(game, game.OTHER_QUEUE, writes) && WaitsForRead(game, game.QUEUE, draws), "off, as before the first generated frame: the presenting queue's first submission waits, whatever it does, and no other queue's");
#if DEVELOPMENT
   present();
   check(reads.renewed == 0 && reads.sent.lowLatencyMode, "still off after it with the setting off");
   paces = true;
#endif
   present();
   check(reads.renewed == 1, "on: the driver's low latency mode is sent again");
   check(RunsAtOnce(game, game.QUEUE, draws) && RunsAtOnce(game, game.OTHER_QUEUE, draws), "a submission without the inputs doesn't wait");
   check(WaitsForRead(game, game.QUEUE, writes), "one that tags them does");
   check(RunsAtOnce(game, game.QUEUE, writes), "the next one has nothing to wait for");
   for (const auto& [list, name] : {std::pair(references, "one that uses them does too"), std::pair(primary, "and one whose secondary command buffer does, recorded before it was on"), std::pair(unknown, "and one that isn't known")})
   {
      present();
      check(WaitsForRead(game, game.QUEUE, list), name);
   }
   present();
   check(WaitsForRead(game, game.OTHER_QUEUE, writes), "on another queue as well");

   const VkCommandBuffer ui_alpha = game.AddList();
   game.Tag(ui_alpha, Database::Fg::UI_ALPHA, std::make_shared<int>());
   present();
   check(RunsAtOnce(game, game.QUEUE, ui_alpha), "one with the UI's alpha doesn't while the provider hasn't got it");
   game.Execute(ui_alpha);
   present();
   check(WaitsForRead(game, game.QUEUE, ui_alpha), "and does once it has");

   // While the provider takes the present
   std::thread thread;
   std::atomic<bool> is_done = false;
   bool ran = false, waited = false;
   reads.during_present = [&] {
      std::thread([&] { ran = RunsAtOnce(game, game.OTHER_QUEUE, draws); }).join();
      ran &= RunsAtOnce(game, game.OTHER_QUEUE, writes); // Would wait for itself
      thread = std::thread([&] {
         Submit(game, game.OTHER_QUEUE, writes);
         is_done = true;
      });
      Sleep(30);
      waited = !is_done;
   };
   const uint32_t waits = reads.waits;
   present();
   reads.during_present = {};
   {
      std::unique_lock lock(reads.mutex);
      waited &= reads.changed.wait_for(lock, std::chrono::seconds(1), [&] { return reads.waits != waits; }) && !is_done;
   }
   SetRead(reads.last);
   thread.join();
   check(ran, "during a present, one without the inputs doesn't wait, nor the presenting thread");
   check(waited, "another thread's with them waits for its end, then for its read");

   check(IsSleepOff(), "the driver's low latency is off");
   reads.generates = false;
   present();
   check(IsSleepOff(), "still after a single frame without a generated one");
   for (uint32_t i = 0; i < 3; i++)
      present();
   check(!IsSleepOff() && reads.sent.minimumIntervalUs == 5 && reads.renewed == 2, "it's Streamline's again once DLSS-G has paused");
   reads.generates = true;
   present();
   present();
   check(IsSleepOff() && reads.renewed == 3, "and off when it generates again");
   is_on = false;
   present();
   check(!IsSleepOff() && reads.renewed == 4, "and Streamline's at once with frame generation off");
   is_on = true;
   present();
   present();
#if DEVELOPMENT
   paces = false;
   present();
   check(!IsSleepOff() && RunsAtOnce(game, game.OTHER_QUEUE, writes) && WaitsForRead(game, game.QUEUE, draws), "with the setting off all is as before");
   paces = true;
   present();
#endif
   check(IsSleepOff() && unpaced_logs == 0, "on again, and the log never told of anything missing");

   // The thread that waits for a frame's end is in its wait
   reads.is_stuck = true;
   present();
   {
      std::unique_lock lock(reads.mutex);
      reads.changed.wait_for(lock, std::chrono::seconds(1), [] { return reads.is_inside; });
   }
   reads.generates = false;
   present();
   {
      std::scoped_lock lock(reads.mutex);
      check(reads.is_inside, "a present without a generated frame doesn't wait for that thread");
      reads.is_stuck = false;
      reads.changed.notify_all();
   }
   reads.generates = true;
   present();
   check(IsSleepOff() && WaitsForRead(game, game.OTHER_QUEUE, writes), "it goes on after");

   // Presented with another swapchain, without memory for the semaphores that takes
   game.Execute(writes);
   FG::Vulkan::UpdateAtPresent(*vulkan, {&game.swapchain, 1});
   const VkSwapchainKHR swapchains[] = {game.swapchain, ToHandle<VkSwapchainKHR>(1002)};
   const uint32_t images[] = {0, 0};
   const VkSemaphore semaphore = ToHandle<VkSemaphore>(41);
   const VkPresentInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &semaphore, .swapchainCount = 2, .pSwapchains = swapchains, .pImageIndices = images};
   const bool failed = vulkan->queue_present(game.QUEUE, &info) == VK_ERROR_OUT_OF_HOST_MEMORY;
   std::thread([&] { ran = RunsAtOnce(game, game.OTHER_QUEUE, writes); }).join();
   check(failed && ran && warnings == 0, "nothing waits for a present that failed before the provider got it");
   check(warnings == 0, "no wait took too long");
}

void TestUnpaced()
{
   constexpr uint32_t MANY = 40; // More than it takes to be logged
   const auto check = [](bool passed, const char* name) { Check(passed, "Vulkan, with another version of Streamline", name); };
   for (const bool asks : {false, true})
   {
      StartReads(!asks, asks);
      paces = true;
      VulkanGame game;
      game.data->SetOutputResolution(FRAME_SIZE);
      const VkCommandBuffer writes = game.AddList(), draws = game.AddList();
      game.Tag(writes, DEPTH);
      game.Tag(writes, MOTION_VECTORS);
      const auto present = [&](uint32_t count) {
         for (uint32_t i = 0; i < count; i++)
         {
            game.Execute(writes);
            SetRead(reads.last);
            game.Present();
         }
      };
      present(MANY);
      if (!asks)
      {
         check(reads.renewed == 0 && RunsAtOnce(game, game.OTHER_QUEUE, writes) && WaitsForRead(game, game.QUEUE, draws), "that doesn't ask Luma for the driver's low latency: all is as before");
         check(unpaced_logs == 1, "the log tells it once");
         continue;
      }
      check(reads.renewed == 0 && reads.sent.lowLatencyMode && RunsAtOnce(game, game.QUEUE, writes), "that has no semaphore for the inputs: the driver sleeps, and nothing waits, as before");
      check(unpaced_logs == 1, "the log tells it once");
      reads.reports = true;
      present(2);
      check(IsSleepOff() && WaitsForRead(game, game.OTHER_QUEUE, writes), "they are waited for once it has");
      reads.reports = false;
      present(4);
      check(!IsSleepOff() && RunsAtOnce(game, game.QUEUE, writes), "and no longer without it");
   }
   check(warnings == 0, "no wait took too long");
}
#endif
} // namespace

int main()
{
   setvbuf(stdout, nullptr, _IONBF, 0); // A crash comes after the last check
   FG::SetOptions({.enable = true});
   Database::RegisterRuntimeDefaults();
   Database::RegisterRuntimeTexture("other", Database::Invalidation::None);
#if TEST_PACING
   TestPacing();
   TestUnpaced();
#else
   TestTags<D3D11Game>();
   TestTags<D3D12Game>();
   TestCamera<D3D11Game>();
   TestCamera<D3D12Game>();
   TestCamera<VulkanGame>();
   TestImmediateCamera();
#endif
   std::printf("%d failed\n", failures);
   return failures;
}
