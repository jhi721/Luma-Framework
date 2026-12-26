// What a 32 bit Vulkan game needs of the driver for the upscalers of its 64 bit helper: D3D textures and fences the helper creates, which the game
// imports as images and timeline semaphores with Core's VulkanImports.cpp. Nothing else of Luma's runs here.
// VulkanInteropTest.exe <helper.exe> <11|12> <nvidia|amd>: the game. The helper is the x64 build of this file, which the game starts with
// <game's process id> <mapping> <11|12> helper. "Run.cmd" builds and runs both. The exit code isn't 0 after a failure.

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <format>
#include <vector>

#include "Resources/Vulkan/VulkanImports.hpp"

#include "VulkanApp.hpp"

namespace Imports = Luma::Resources::Imports::Vulkan;

// ---- Core's services ----

Luma::Hooks::Scope::Guard::Guard() = default;
Luma::Hooks::Scope::Guard::~Guard() = default;

std::shared_ptr<Luma::Hooks::Vulkan::InstanceDispatch> Luma::Hooks::Vulkan::FindInstance(const void*)
{
   auto dispatch = std::make_shared<InstanceDispatch>();
   dispatch->instance = instance;
   dispatch->api_version = VK_API_VERSION_1_3;
   dispatch->get_instance_proc_addr = vkGetInstanceProcAddr;
   dispatch->get_physical_device_memory_properties = vkGetPhysicalDeviceMemoryProperties;
   return dispatch;
}

namespace {
using Microsoft::WRL::ComPtr;

constexpr uint32_t WIDTH = 1920, HEIGHT = 1080;
constexpr DWORD ANSWER_TIMEOUT = 10000;
constexpr uint64_t FIRST_HOP = 3, HOPS = 100; // The values after those of the other checks

enum class Step : int32_t
{
   Failed = -1,
   Started,
   Created, // The helper's handles are here
   Submitted, // The game's commands and its wait for the helper are queued
   Answered, // The helper's commands are too
   Measure, // The game wants the helper's waits and signals for the hops
   Queued, // They are
   Leave // The helper ends without another signal
};

// Between a 32 bit and a 64 bit process
struct Shared
{
   LUID adapter;
   std::atomic<Step> step;
   int32_t reserved;
   uint64_t textures[2]; // In the game's process: what the game writes, and what the helper copies it to
   uint64_t fences[2]; // The game's signals, and the helper's
};

static_assert(sizeof(Shared) == 48 && std::atomic<Step>::is_always_lock_free);

bool WaitFor(const Shared& shared, Step step)
{
   for (const ULONGLONG start = GetTickCount64(); shared.step != step; Sleep(1))
   {
      if (shared.step == Step::Failed || GetTickCount64() - start > ANSWER_TIMEOUT)
         return false;
   }
   return true;
}

// ---- The helper ----

struct Helper
{
   void Check(HRESULT result, const char* what) const
   {
      if (SUCCEEDED(result))
         return;
      shared.step = Step::Failed;
      Fail(what, result);
   }

   uint64_t Give(HANDLE handle) const
   {
      HANDLE result = nullptr;
      if (!DuplicateHandle(GetCurrentProcess(), handle, game, &result, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE))
         Check(HRESULT_FROM_WIN32(GetLastError()), "DuplicateHandle");
      return uintptr_t(result);
   }

   // The game's wait is queued before the signal it waits for
   void WaitForGame() const
   {
      shared.step = Step::Created;
      if (!WaitFor(shared, Step::Submitted))
         Check(E_FAIL, "the game's commands");
      Sleep(50);
   }

   void RunD3D11(IDXGIAdapter1* adapter)
   {
      ComPtr<ID3D11Device> base;
      ComPtr<ID3D11DeviceContext> immediate;
      ComPtr<ID3D11Device5> device11;
      ComPtr<ID3D11DeviceContext4> context;
      Check(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &base, nullptr, &immediate), "D3D11CreateDevice");
      Check(base.As(&device11), "ID3D11Device5");
      Check(immediate.As(&context), "ID3D11DeviceContext4");
      ComPtr<ID3D11Texture2D> textures[2];
      ComPtr<ID3D11Fence> fences[2];
      const D3D11_TEXTURE2D_DESC desc = {WIDTH, HEIGHT, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
         D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED};
      for (int i = 0; i < 2; i++)
      {
         HANDLE handle = nullptr;
         ComPtr<IDXGIResource1> resource;
         Check(device11->CreateTexture2D(&desc, nullptr, &textures[i]), "CreateTexture2D");
         Check(textures[i].As(&resource), "IDXGIResource1");
         Check(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle), "a D3D11 texture's CreateSharedHandle");
         shared.textures[i] = Give(handle);
         Check(device11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fences[i])), "ID3D11Device5::CreateFence");
         Check(fences[i]->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle), "a D3D11 fence's CreateSharedHandle");
         shared.fences[i] = Give(handle);
      }
      WaitForGame();
      Check(context->Wait(fences[0].Get(), 1), "ID3D11DeviceContext4::Wait");
      context->CopyResource(textures[1].Get(), textures[0].Get());
      Check(context->Signal(fences[1].Get(), 1), "ID3D11DeviceContext4::Signal");
      context->Flush();
      Leave([&](uint64_t value) {
         Check(context->Wait(fences[0].Get(), value), "ID3D11DeviceContext4::Wait");
         Check(context->Signal(fences[1].Get(), value), "ID3D11DeviceContext4::Signal");
         context->Flush();
      });
   }

   void RunD3D12(IDXGIAdapter1* adapter)
   {
      ComPtr<ID3D12Device> device12;
      ComPtr<ID3D12CommandQueue> queue;
      ComPtr<ID3D12CommandAllocator> allocator;
      ComPtr<ID3D12GraphicsCommandList> list;
      Check(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device12)), "D3D12CreateDevice");
      constexpr D3D12_COMMAND_QUEUE_DESC QUEUE = {.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE};
      Check(device12->CreateCommandQueue(&QUEUE, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
      Check(device12->CreateCommandAllocator(QUEUE.Type, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
      Check(device12->CreateCommandList(0, QUEUE.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
      ComPtr<ID3D12Resource> textures[2];
      ComPtr<ID3D12Fence> fences[2];
      constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      constexpr D3D12_RESOURCE_DESC DESC = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
         .Width = WIDTH,
         .Height = HEIGHT,
         .DepthOrArraySize = 1,
         .MipLevels = 1,
         .Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
         .SampleDesc = {1, 0},
         .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      for (int i = 0; i < 2; i++)
      {
         HANDLE handle = nullptr;
         Check(device12->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_SHARED, &DESC, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&textures[i])), "CreateCommittedResource");
         Check(device12->CreateSharedHandle(textures[i].Get(), nullptr, GENERIC_ALL, nullptr, &handle), "a D3D12 texture's CreateSharedHandle");
         shared.textures[i] = Give(handle);
         Check(device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fences[i])), "ID3D12Device::CreateFence");
         Check(device12->CreateSharedHandle(fences[i].Get(), nullptr, GENERIC_ALL, nullptr, &handle), "a D3D12 fence's CreateSharedHandle");
         shared.fences[i] = Give(handle);
      }
      WaitForGame();
      D3D12_RESOURCE_BARRIER barriers[2] = {
         {.Transition = {textures[0].Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE}},
         {.Transition = {textures[1].Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST}}};
      list->ResourceBarrier(2, barriers);
      list->CopyResource(textures[1].Get(), textures[0].Get());
      for (auto& barrier : barriers)
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      list->ResourceBarrier(2, barriers);
      Check(list->Close(), "ID3D12GraphicsCommandList::Close");
      Check(queue->Wait(fences[0].Get(), 1), "ID3D12CommandQueue::Wait");
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      Check(queue->Signal(fences[1].Get(), 1), "ID3D12CommandQueue::Signal");
      Leave([&](uint64_t value) {
         Check(queue->Wait(fences[0].Get(), value), "ID3D12CommandQueue::Wait");
         Check(queue->Signal(fences[1].Get(), value), "ID3D12CommandQueue::Signal");
      });
   }

   // As a crash would, with the game waiting for a signal
   template <typename QueueHop>
   [[noreturn]] void Leave(const QueueHop& queue_hop) const
   {
      shared.step = Step::Answered;
      if (WaitFor(shared, Step::Measure))
      {
         for (uint64_t i = 0; i < HOPS; i++)
            queue_hop(FIRST_HOP + i);
         shared.step = Step::Queued;
      }
      WaitFor(shared, Step::Leave);
      TerminateProcess(GetCurrentProcess(), 0);
      std::unreachable();
   }

   HANDLE game;
   Shared& shared;
};

int RunHelper(char** argv)
{
   const HANDLE game = OpenProcess(PROCESS_DUP_HANDLE, FALSE, strtoul(argv[1], nullptr, 10));
   HANDLE mapping = nullptr;
   DuplicateHandle(game, HANDLE(uintptr_t(strtoull(argv[2], nullptr, 10))), GetCurrentProcess(), &mapping, 0, FALSE, DUPLICATE_SAME_ACCESS);
   auto* shared = static_cast<Shared*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Shared)));
   if (!shared)
      Fail("the helper's mapping", GetLastError());
   Helper helper = {game, *shared};
   ComPtr<IDXGIFactory4> factory;
   ComPtr<IDXGIAdapter1> adapter;
   helper.Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
   helper.Check(factory->EnumAdapterByLuid(shared->adapter, IID_PPV_ARGS(&adapter)), "EnumAdapterByLuid");
   if (atoi(argv[3]) == 12)
      helper.RunD3D12(adapter.Get());
   else
      helper.RunD3D11(adapter.Get());
   return 0;
}

// ---- The game ----

Luma::Hooks::Vulkan::DeviceDispatch dispatch;
VkSemaphore semaphores[2] = {}; // The game's signals, and the helper's

// A driver's call that never returns can't be left in another way. Nothing of the test stays on the gpu then: the queue's wait gets its value first.
void WatchForHang()
{
   std::thread([] {
      Sleep(60000);
      if (const VkSemaphore semaphore = semaphores[1])
      {
         const VkSemaphoreSignalInfo release = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = semaphore, .value = 1000};
         dispatch.functions.SignalSemaphore(device, &release);
         Sleep(1000);
      }
      Fail("the test hangs", 60);
   }).detach();
}

void PrintDriver()
{
   const auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"));
   VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
   VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
   get_properties(physical_device, &properties);
   printf("  %s, driver %s\n", properties.properties.deviceName, driver.driverInfo);
}

void CreateInteropDevice(uint32_t family)
{
   const VkDeviceQueueCreateInfo queue = GetQueueInfo(family);
   std::vector<const char*> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME}; // For the functions of VulkanApp.hpp
   extensions.append_range(Imports::DEVICE_EXTENSIONS);
   const VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, .timelineSemaphore = VK_TRUE};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &timeline,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue,
      .enabledExtensionCount = uint32_t(extensions.size()),
      .ppEnabledExtensionNames = extensions.data()});
   dispatch.device = device;
   dispatch.physical_device = physical_device;
   dispatch.creation.extensions.assign(extensions.begin(), extensions.end());
   // By the names of Vulkan 1.3: null for those of an extension the device doesn't have
#define LOAD_OWN(name) dispatch.functions.name = reinterpret_cast<PFN_vk##name>(vkGetDeviceProcAddr(device, "vk" #name));
#define LOAD_HOOKED(group, name) LOAD_OWN(name)
   LUMA_VULKAN_HOOKED_FUNCTIONS(LOAD_HOOKED)
   LUMA_VULKAN_OWN_FUNCTIONS(LOAD_OWN)
}

// The refusals first: this device was made with all of it
LUID GetAdapter()
{
   using Luma::Hooks::Vulkan::UpscalerFeature;
   const auto gpu = Luma::Hooks::Vulkan::FindInstance(physical_device);
   Report(!Imports::GetAdapter(*gpu, dispatch), "a device without timeline semaphores is refused");
   dispatch.creation.upscaler_features[size_t(UpscalerFeature::TimelineSemaphore)] = true;
   const std::string extension = std::exchange(dispatch.creation.extensions.back(), {});
   Report(!Imports::GetAdapter(*gpu, dispatch), "and one without an extension");
   dispatch.creation.extensions.back() = extension;
   const std::expected<LUID, std::string> adapter = Imports::GetAdapter(*gpu, dispatch);
   if (!adapter)
      Fail(adapter.error().c_str(), 0);
   Report(true, "the device has the LUID of its adapter");
   return *adapter;
}

// Of a handle that is closed now
bool IsClosed(uint64_t handle)
{
   DWORD flags = 0;
   return !GetHandleInformation(HANDLE(uintptr_t(handle)), &flags);
}

bool EndsWithin(VkFence fence, uint64_t milliseconds)
{
   const VkResult result = vkWaitForFences(device, 1, &fence, VK_TRUE, milliseconds * 1'000'000);
   if (result != VK_TIMEOUT)
      Check(result, "vkWaitForFences");
   return result == VK_SUCCESS;
}

// Only a wait, for a value of the helper's semaphore
void QueueWait(VkQueue queue, const uint64_t& value, VkFence fence)
{
   Check(vkResetFences(device, 1, &fence), "vkResetFences");
   constexpr VkPipelineStageFlags STAGE = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   const VkTimelineSemaphoreSubmitInfo values = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &value};
   const VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &values, .waitSemaphoreCount = 1, .pWaitSemaphores = &semaphores[1], .pWaitDstStageMask = &STAGE};
   Check(vkQueueSubmit(queue, 1, &submit, fence), "vkQueueSubmit");
}

// How long the queue is idle between two batches, in microseconds, the median: with the helper's wait and signal in between, or without
double MeasureHops(VkQueue queue, VkCommandPool pool, VkFence fence, bool through_helper)
{
   constexpr VkQueryPoolCreateInfo QUERIES = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
   const VkQueryPool queries = CREATE(QueryPool, QUERIES);
   const auto write_timestamp = reinterpret_cast<PFN_vkCmdWriteTimestamp>(vkGetDeviceProcAddr(device, "vkCmdWriteTimestamp"));
   const auto get_results = reinterpret_cast<PFN_vkGetQueryPoolResults>(vkGetDeviceProcAddr(device, "vkGetQueryPoolResults"));
   const auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties"));
   VkPhysicalDeviceProperties properties;
   get_properties(physical_device, &properties);
   const VkCommandBuffer before = AllocateCommands(pool), after = AllocateCommands(pool);
   std::vector<double> times;
   for (uint64_t value = FIRST_HOP; value < FIRST_HOP + HOPS; value++)
   {
      Begin(before);
      vkCmdResetQueryPool(before, queries, 0, 2);
      write_timestamp(before, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 0);
      End(before);
      Begin(after);
      write_timestamp(after, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, 1);
      End(after);
      constexpr VkPipelineStageFlags STAGE = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      const VkTimelineSemaphoreSubmitInfo signals = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &value},
                                          waits = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &value};
      VkSubmitInfo submits[] = {{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &before},
         {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &after}};
      if (through_helper)
      {
         submits[0].pNext = &signals;
         submits[0].signalSemaphoreCount = 1;
         submits[0].pSignalSemaphores = &semaphores[0];
         submits[1].pNext = &waits;
         submits[1].waitSemaphoreCount = 1;
         submits[1].pWaitSemaphores = &semaphores[1];
         submits[1].pWaitDstStageMask = &STAGE;
      }
      Check(vkResetFences(device, 1, &fence), "vkResetFences");
      Check(vkQueueSubmit(queue, 2, submits, fence), "vkQueueSubmit");
      Wait(fence);
      uint64_t stamps[2] = {};
      Check(get_results(device, queries, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
      times.push_back(double(stamps[1] - stamps[0]) * properties.limits.timestampPeriod / 1000.);
   }
   std::ranges::nth_element(times, times.begin() + times.size() / 2);
   return times[times.size() / 2];
}

// Releases the queue from the CPU
void Signal(uint64_t value)
{
   const VkSemaphoreSignalInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = semaphores[1], .value = value};
   Check(dispatch.functions.SignalSemaphore(device, &info), "vkSignalSemaphore");
}
} // namespace

int main(int argc, char** argv)
{
   if (argc == 5)
      return RunHelper(argv);
   if (argc != 4)
      return 1;
   const int api = atoi(argv[2]);
   printf("%zu bit game, D3D%d helper, %s\n", sizeof(void*) * 8, api, argv[3]);
   WatchForHang();
   CreateInstance("VulkanInteropTest", VK_API_VERSION_1_3, OnMessage);
   FindGpu(argv[3]);
   PrintDriver();
   const uint32_t family = FindGraphicsFamily();
   CreateInteropDevice(family);
   const LUID adapter = GetAdapter();
   const VkQueue queue = GetQueue(family);

   const HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), nullptr);
   auto* shared = mapping ? static_cast<Shared*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Shared))) : nullptr;
   if (!shared)
      Fail("the game's mapping", GetLastError());
   shared->adapter = adapter;
   std::string command = "\"" + std::string(argv[1]) + "\" " + std::to_string(GetCurrentProcessId()) + " " + std::to_string(uintptr_t(mapping)) + " " + argv[2] + " helper";
   STARTUPINFOA startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION helper = {};
   if (!CreateProcessA(argv[1], command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &helper))
      Fail("the helper's start", GetLastError());
   if (!WaitFor(*shared, Step::Created))
      Fail("the helper's textures", int(shared->step.load()));

   const Imports::ImageDesc desc = {.type = api == 12 ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
      .format = VK_FORMAT_R16G16B16A16_SFLOAT,
      .extent = {WIDTH, HEIGHT},
      .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
   const auto gpu = Luma::Hooks::Vulkan::FindInstance(physical_device);
   Report(Imports::CanImport(*gpu, physical_device, desc), "the device can import such a texture");
   Imports::ImageDesc refused = desc;
   refused.extent.width = 1u << 20;
   Report(!Imports::CanImport(*gpu, physical_device, refused), "and not one that is too large");

   const auto owner = std::make_shared<Imports::Owner>(dispatch);
   Report(!Imports::ImportImage(owner, Imports::Handle(), desc) && !Imports::ImportFence(owner, Imports::Handle()), "nothing is imported without a handle");
   std::vector<Imports::AllocatedImage> textures;
   std::vector<Imports::Semaphore> fences;
   VkImage images[2];
   bool closed = true;
   for (int i = 0; i < 2; i++)
   {
      auto image = Imports::ImportImage(owner, Imports::Handle(HANDLE(uintptr_t(shared->textures[i]))), desc);
      if (!image)
         Fail(image.error().step.data(), image.error().result);
      closed &= IsClosed(shared->textures[i]);
      auto semaphore = Imports::ImportFence(owner, Imports::Handle(HANDLE(uintptr_t(shared->fences[i]))));
      if (!semaphore)
         Fail(semaphore.error().step.data(), semaphore.error().result);
      closed &= IsClosed(shared->fences[i]);
      images[i] = image->handle;
      semaphores[i] = semaphore->handle;
      textures.push_back(std::move(*image));
      fences.push_back(std::move(*semaphore));
   }
   Report(closed, "the helper's textures and fences are the game's images and semaphores, their handles are closed");

   const VkCommandPool pool = CreateCommandPool(family);
   const Buffer buffer = CreateBuffer(VkDeviceSize(WIDTH) * HEIGHT * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
   const VkCommandBuffer before = AllocateCommands(pool), after = AllocateCommands(pool);
   Begin(before);
   Imports::BeginImages(dispatch.functions, before, images);
   constexpr VkClearColorValue COLOR = {{1.f, 0.5f, 2.f, 0.25f}};
   vkCmdClearColorImage(before, images[0], VK_IMAGE_LAYOUT_GENERAL, &COLOR, 1, &COLOR_RANGE);
   Imports::GiveImages(dispatch.functions, before, family, images);
   End(before);
   Begin(after);
   Imports::TakeImages(dispatch.functions, after, family, std::span(images).subspan(1));
   Transition(after, images[1], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   CopyToBuffer(after, images[1], WIDTH, HEIGHT, buffer);
   End(after);

   // Both parts of the frame in one vkQueueSubmit, before the helper has queued anything
   constexpr uint64_t FIRST = 1;
   constexpr VkPipelineStageFlags STAGE = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   const VkTimelineSemaphoreSubmitInfo signals = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &FIRST};
   const VkTimelineSemaphoreSubmitInfo waits = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &FIRST};
   const VkSubmitInfo submits[] = {{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                      .pNext = &signals,
                                      .commandBufferCount = 1,
                                      .pCommandBuffers = &before,
                                      .signalSemaphoreCount = 1,
                                      .pSignalSemaphores = &semaphores[0]},
      {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .pNext = &waits,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &semaphores[1],
         .pWaitDstStageMask = &STAGE,
         .commandBufferCount = 1,
         .pCommandBuffers = &after}};
   const VkFence fence = CreateFence();
   const ULONGLONG start = GetTickCount64();
   Check(vkQueueSubmit(queue, uint32_t(std::size(submits)), submits, fence), "vkQueueSubmit");
   const ULONGLONG submitted = GetTickCount64() - start;
   Report(submitted < 40, "the submit doesn't wait for the helper", std::to_string(submitted) + " ms");
   shared->step = Step::Submitted;
   const bool answered = EndsWithin(fence, 5000);
   Report(answered, "the queue goes on at the helper's signal");
   if (!answered) // Nothing stays queued
      Signal(FIRST);
   Wait(fence);
   size_t wrong = 0;
   constexpr uint16_t EXPECTED[] = {0x3C00, 0x3800, 0x4000, 0x3400};
   for (size_t i = 0; i < size_t(WIDTH) * HEIGHT; i++)
      wrong += memcmp(buffer.data + i * 8, EXPECTED, sizeof(EXPECTED)) != 0;
   Report(wrong == 0, "the helper's copy of the game's image", std::to_string(wrong) + " wrong pixels");
   if (!answered || !WaitFor(*shared, Step::Answered))
      Fail("the helper's answer", int(shared->step.load()));

   constexpr uint64_t SECOND = 2;
   QueueWait(queue, SECOND, fence);
   const bool waited = !EndsWithin(fence, 100);
   Report(waited, "the queue waits for a signal that doesn't come");
   if (waited)
      Signal(SECOND);
   Report(EndsWithin(fence, 1000), "and the game releases it");

   shared->step = Step::Measure;
   if (!WaitFor(*shared, Step::Queued))
      Fail("the helper's hops", int(shared->step.load()));
   const double alone = MeasureHops(queue, pool, fence, false), hops = MeasureHops(queue, pool, fence, true);
   Report(true, "the queue between two batches", std::format("{:.0f} us, through the helper {:.0f} us", alone, hops));

   constexpr uint64_t THIRD = FIRST_HOP + HOPS;
   QueueWait(queue, THIRD, fence);
   shared->step = Step::Leave;
   WaitForSingleObject(helper.hProcess, 5000);
   const bool released = EndsWithin(fence, 1000);
   uint64_t value = 0;
   Check(dispatch.functions.GetSemaphoreCounterValue(device, semaphores[1], &value), "vkGetSemaphoreCounterValue");
   char text[40];
   sprintf_s(text, "the semaphore is 0x%llX", value);
   Report(released, "a helper that ends releases the queue", text);
   if (!released)
      Signal(THIRD);
   Wait(fence);

   textures.clear();
   fences.clear();
   DestroyDevice();
   EndApp();
}
