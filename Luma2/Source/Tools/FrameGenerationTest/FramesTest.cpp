// Which frame's images and camera a present gives frame generation, on every API, while the game records the next frame already: Luma's own database, device data and
// frame generation, with D3D's software devices, a Vulkan device made of nothing, and a provider that only notes what it's given. No GPU is used.

#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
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
   if (level != Level::Info)
      std::printf("log: %.*s\n", int(message.size()), message.data());
}

bool Settings::IsEnabled() { return true; }

std::optional<Settings::Value> Settings::GetValue(std::string_view key)
{
   if (key == FG::Keys::FG_ENABLED.key)
      return true;
   return key == FG::Keys::FG_PROVIDER.key ? std::optional<Value>(int32_t(FG::Provider::FsrFg)) : std::nullopt;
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
   FG::Capabilities capabilities;

   FG::Type GetType() const override { return FG::Type::FsrFg; }

   std::string FindStartObstacle(uint32_t) const override { return {}; }

   std::span<const std::string_view> GetRefusedExtensions() const override { return {}; }

   std::optional<FG::LowLatencyType> GetLowLatency() const override { return std::nullopt; }

   const FG::Capabilities& GetCapabilities() const override { return capabilities; }

   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch&) override { return {}; }

   void OnCreateDevice(const DeviceDispatch&, std::span<const Hooks::Vulkan::AddedQueues>) override {}

   std::expected<VkSwapchainKHR, std::string> CreateSwapchain(const VkSwapchainCreateInfoKHR&, HWND) override { return ToHandle<VkSwapchainKHR>(1001); }

   void DestroySwapchain() override {}

   VkResult GetImages(uint32_t*, VkImage*) override { return VK_SUCCESS; }

   VkResult Acquire(uint64_t, VkSemaphore, VkFence, uint32_t*) override { return VK_SUCCESS; }

   VkResult Present(VkQueue, const VkPresentInfoKHR&) override { return VK_SUCCESS; }

   void SetHdrMetadata(const VkHdrMetadataEXT&) override {}

   VkResult WaitIdle() override { return VK_SUCCESS; }

   bool BeginFrame(const FG::Vulkan::FrameRequest& frame) override
   {
      given = {frame.inputs.constants, frame.inputs.depth && frame.inputs.motion_vectors};
      return frame.config.generate;
   }

   FG::Vulkan::PresentResult EndFrame(uint64_t) override { return {}; }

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

   void Tag(List list, uint64_t name)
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
      vulkan->queue_present(VK_NULL_HANDLE, &info);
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
} // namespace

int main()
{
   setvbuf(stdout, nullptr, _IONBF, 0); // A crash comes after the last check
   FG::SetOptions({.enable = true});
   Database::RegisterRuntimeDefaults();
   Database::RegisterRuntimeTexture("other", Database::Invalidation::None);
   TestTags<D3D11Game>();
   TestTags<D3D12Game>();
   TestCamera<D3D11Game>();
   TestCamera<D3D12Game>();
   TestCamera<VulkanGame>();
   TestImmediateCamera();
   std::printf("%d failed\n", failures);
   return failures;
}
