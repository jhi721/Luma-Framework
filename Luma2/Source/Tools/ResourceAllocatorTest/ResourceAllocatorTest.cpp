// When the D3D11 and D3D12 allocators give back Luma's textures that nothing used for a while (Invalidation::Idle), on a device of the GPU's.
// Usage: ResourceAllocatorTest.exe <vendor id in hex: 10DE or 1002>. Exit code: the failures.

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"

using namespace Luma;
using Microsoft::WRL::ComPtr;
using Resources::Allocator::GetStats;
using Resources::Allocator::GetTextures;
using Resources::Allocator::TextureDesc;
using Resources::Allocator::Usage;
using Resources::Database::Invalidation;
namespace D11 = Resources::Allocator::D3D11;
namespace D12 = Resources::Allocator::D3D12;

namespace Luma {
void Log::Write(Level, std::string_view message) { std::printf("  log: %.*s\n", int(message.size()), message.data()); }

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}
} // namespace Hooks
} // namespace Luma

namespace {
constexpr uint32_t FRAMES = 8;
constexpr uint64_t IDLE = 1, KEPT = 2;
constexpr UINT SIZE = 256;
constexpr TextureDesc IDLE_DESC = {.name = "idle", .width = SIZE, .height = SIZE, .format = DXGI_FORMAT_R16G16B16A16_FLOAT, .usage = Usage::ShaderRead | Usage::UnorderedAccess, .invalidation = Invalidation::Idle};
constexpr TextureDesc KEPT_DESC = {.name = "kept", .width = SIZE, .height = SIZE, .format = DXGI_FORMAT_R16G16B16A16_FLOAT, .invalidation = Invalidation::SwapchainResize};
int failures = 0;

void Check(bool passed, const char* api, const char* name)
{
   std::printf("  %s %s: %s\n", passed ? "ok  " : "FAIL", api, name);
   failures += passed ? 0 : 1;
}

void CheckResult(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   std::printf("%s failed (0x%08lX)\n", what, result);
   std::exit(1);
}

bool Lists(std::string_view name)
{
   return std::ranges::contains(GetTextures(), name, &Resources::Allocator::TextureInfo::name);
}

// What is the same on both: `acquire` gives the texture of a key, `find` tells if there is one, `present` ends that many frames
template <typename Acquire, typename Find, typename Present>
void TestRules(const char* api, Acquire&& acquire, Find&& find, Present&& present)
{
   Check(acquire(IDLE, IDLE_DESC).created && acquire(KEPT, KEPT_DESC).created && GetStats().textures == 2 && Lists("idle") && Lists("kept"), api, "two textures, listed");
   Check(GetTextures().front().bytes >= uint64_t(SIZE) * SIZE * 8, api, "with their size");
   present(FRAMES - 1);
   Check(!acquire(IDLE, IDLE_DESC).created, api, "used again in time, it's the same");
   for (uint32_t i = 0; i < 4; i++)
   {
      present(FRAMES - 1);
      Check(find(IDLE), api, "found every few frames, it stays");
   }
   present(FRAMES);
   Check(!find(IDLE) && find(KEPT) && GetStats().textures == 1 && !Lists("idle"), api, "released once nothing used it, unlike the one that didn't ask for it");
   Check(acquire(IDLE, IDLE_DESC).created && !acquire(IDLE, IDLE_DESC).created && !acquire(KEPT, KEPT_DESC).created, api, "back, its contents are said to be new");
}

void TestD3D11(IDXGIAdapter1* adapter)
{
   constexpr const char* API = "D3D11";
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context, deferred;
   CheckResult(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_DEBUG, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context), "D3D11CreateDevice");
   ComPtr<ID3D11InfoQueue> messages;
   CheckResult(device.As(&messages), "ID3D11InfoQueue");
   D3D11_MESSAGE_SEVERITY severities[] = {D3D11_MESSAGE_SEVERITY_INFO};
   D3D11_INFO_QUEUE_FILTER filter = {.DenyList = {.NumSeverities = 1, .pSeverityList = severities}};
   CheckResult(messages->PushStorageFilter(&filter), "PushStorageFilter");
   D11::CreateDeviceObjects(device.Get());
   const auto acquire = [&](uint64_t key, const TextureDesc& desc) { return D11::Acquire(device.Get(), key, desc).value_or(D11::Texture()); };
   const auto present = [&](uint32_t count) {
      for (uint32_t i = 0; i < count; i++)
         D11::ReleaseIdle(device.Get(), FRAMES);
   };
   TestRules(API, acquire, [&](uint64_t key) { return D11::Find(device.Get(), key).has_value(); }, present);

   // A command list that the game runs later
   CheckResult(device->CreateDeferredContext(0, &deferred), "CreateDeferredContext");
   constexpr float VALUE[4] = {1.f, 2.f, 3.f, 4.f};
   deferred->ClearUnorderedAccessViewFloat(acquire(IDLE, IDLE_DESC).uav, VALUE);
   ComPtr<ID3D11CommandList> list;
   CheckResult(deferred->FinishCommandList(FALSE, &list), "FinishCommandList");
   present(FRAMES);
   Check(!D11::Find(device.Get(), IDLE), API, "released while a command list has it");
   context->ExecuteCommandList(list.Get(), FALSE);
   context->Flush();
   list.Reset();

   std::atomic<bool> stops = false;
   std::vector<std::jthread> threads;
   for (uint32_t i = 0; i < 4; i++)
      threads.emplace_back([&] {
         ComPtr<ID3D11DeviceContext> own;
         CheckResult(device->CreateDeferredContext(0, &own), "CreateDeferredContext");
         while (!stops)
         {
            for (uint32_t j = 0; j < 16; j++)
            {
               if (const auto texture = D11::Acquire(device.Get(), IDLE, IDLE_DESC))
                  own->ClearUnorderedAccessViewFloat(texture->uav, VALUE);
            }
            ComPtr<ID3D11CommandList> recorded;
            CheckResult(own->FinishCommandList(FALSE, &recorded), "FinishCommandList");
         }
      });
   for (uint32_t i = 0; i < 5000; i++)
      D11::ReleaseIdle(device.Get(), FRAMES * 1000); // The pointers are only valid for the frame
   stops = true;
   threads.clear();
   present(FRAMES);
   D11::ReleaseDeviceObjects(device.Get());
   Check(GetStats().textures == 0, API, "nothing is left after the device");
   Check(messages->GetNumStoredMessages() == 0, API, "the debug layer has nothing to say");
}

void TestD3D12(IDXGIAdapter1* adapter)
{
   constexpr const char* API = "D3D12";
   ComPtr<ID3D12Debug> debug;
   CheckResult(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)), "D3D12GetDebugInterface");
   debug->EnableDebugLayer();
   ComPtr<ID3D12Device> device;
   CheckResult(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
   ComPtr<ID3D12InfoQueue> messages;
   CheckResult(device.As(&messages), "ID3D12InfoQueue");
   D3D12_MESSAGE_SEVERITY severities[] = {D3D12_MESSAGE_SEVERITY_INFO};
   D3D12_INFO_QUEUE_FILTER filter = {.DenyList = {.NumSeverities = 1, .pSeverityList = severities}};
   CheckResult(messages->PushStorageFilter(&filter), "PushStorageFilter");
   ComPtr<ID3D12CommandQueue> queue;
   constexpr D3D12_COMMAND_QUEUE_DESC QUEUE = {D3D12_COMMAND_LIST_TYPE_DIRECT};
   CheckResult(device->CreateCommandQueue(&QUEUE, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
   ComPtr<ID3D12Fence> gate, done;
   CheckResult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)), "CreateFence");
   CheckResult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)), "CreateFence");
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   CheckResult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
   CheckResult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
   D12::CreateDeviceObjects(device.Get());
   constexpr D3D12_RESOURCE_STATES STATE = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
   const auto acquire = [&](uint64_t key, const TextureDesc& desc) { return D12::Acquire(device.Get(), key, desc, key == IDLE ? STATE : D3D12_RESOURCE_STATE_COMMON).value_or(D12::Texture()); };
   const auto present = [&](uint32_t count) {
      for (uint32_t i = 0; i < count; i++)
         D12::ReleaseIdle(device.Get(), FRAMES);
   };
   const auto find = [&](uint64_t key) { return D12::Find(device.Get(), key).has_value(); };
   TestRules(API, acquire, find, present);

   // As the hooks: what a list references goes to the queue when it's executed, and leaves the list when it's reset
   const auto execute = [&] {
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      Hooks::Lifetime::D3D12::MoveReferencesToQueue(queue.Get(), 1, lists);
   };
   uint64_t value = 0;
   const auto wait = [&] {
      CheckResult(queue->Signal(done.Get(), ++value), "Signal");
      CheckResult(done->SetEventOnCompletion(value, nullptr), "SetEventOnCompletion");
   };
   const auto reset = [&] {
      Hooks::Lifetime::D3D12::ForgetReferences(list.Get());
      CheckResult(allocator->Reset(), "Reset");
      CheckResult(list->Reset(allocator.Get(), nullptr), "Reset");
   };
   const auto record = [&](ID3D12GraphicsCommandList* commands) {
      if (ID3D12Resource* const resource = D12::Reference(commands, device.Get(), IDLE))
      {
         D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV};
         barrier.UAV.pResource = resource;
         commands->ResourceBarrier(1, &barrier);
         commands->DiscardResource(resource, nullptr);
      }
   };
   acquire(IDLE, IDLE_DESC);
   record(list.Get());
   present(3 * FRAMES);
   Check(find(IDLE), API, "one that a list has recorded stays");
   CheckResult(list->Close(), "Close");
   CheckResult(queue->Wait(gate.Get(), 1), "Wait");
   execute();
   present(3 * FRAMES);
   Check(find(IDLE), API, "and while the GPU waits to run it");
   CheckResult(gate->Signal(1), "Signal");
   wait();
   present(3 * FRAMES);
   Check(find(IDLE), API, "and after, as the list can run again");
   execute();
   wait();
   reset();
   CheckResult(list->Close(), "Close");
   execute(); // The queue lets go of what the GPU finished with
   present(2 * FRAMES);
   Check(!find(IDLE), API, "until it's reset");

   std::atomic<bool> stops = false;
   std::atomic<uint32_t> created = 0;
   std::vector<std::jthread> threads;
   for (uint32_t i = 0; i < 4; i++)
      threads.emplace_back([&] {
         ComPtr<ID3D12CommandAllocator> own_allocator;
         ComPtr<ID3D12GraphicsCommandList> own;
         CheckResult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&own_allocator)), "CreateCommandAllocator");
         CheckResult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, own_allocator.Get(), nullptr, IID_PPV_ARGS(&own)), "CreateCommandList");
         while (!stops)
         {
            created += acquire(IDLE, IDLE_DESC).created;
            record(own.Get());
            CheckResult(own->Close(), "Close");
            Hooks::Lifetime::D3D12::ForgetReferences(own.Get());
            CheckResult(own_allocator->Reset(), "Reset");
            CheckResult(own->Reset(own_allocator.Get(), nullptr), "Reset");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
         }
      });
   for (uint32_t i = 0; i < 100'000 || created < 2; i++)
      present(1);
   stops = true;
   threads.clear();
   wait();
   D12::ReleaseDeviceObjects(device.Get());
   Check(GetStats().textures == 0, API, "nothing is left after the device");
   Check(messages->GetNumStoredMessages() == 0, API, "the debug layer has nothing to say");
}
} // namespace

int main(int argc, char** argv)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   const UINT vendor = argc > 1 ? UINT(std::strtoul(argv[1], nullptr, 16)) : 0;
   ComPtr<IDXGIFactory6> factory;
   CheckResult(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
   ComPtr<IDXGIAdapter1> adapter;
   DXGI_ADAPTER_DESC1 desc = {};
   for (UINT i = 0; desc.VendorId != vendor || vendor == 0; i++)
   {
      if (vendor == 0 || factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf())) != S_OK)
      {
         std::printf("usage: ResourceAllocatorTest.exe <10DE or 1002, of a GPU that's there>\n");
         return 1;
      }
      CheckResult(adapter->GetDesc1(&desc), "GetDesc1");
   }
   TestD3D11(adapter.Get());
   TestD3D12(adapter.Get());
   std::printf("%d failures\n", failures);
   return failures;
}
