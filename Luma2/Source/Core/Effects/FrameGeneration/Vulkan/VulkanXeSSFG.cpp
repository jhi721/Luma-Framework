#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"

#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <ranges>
#include <utility>
#include <vector>

#include <dxgi1_6.h>
#include <wrl/client.h>
#include <wrl/event.h>

#include "Display/D3D12/D3D12Fence.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationProviders.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanSharedImages.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanImports.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "System/Modules.hpp"
#endif

namespace Luma::Effects::FG::Vulkan {
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
namespace {
namespace Imports = Resources::Imports::Vulkan;
namespace Adapters = D3D12::Providers;
using Microsoft::WRL::ComPtr;

// XeSS-FG only presents through a D3D12 swapchain of its own. So the game gets images of Luma's: each present copies the frame and its inputs into
// textures shared with a D3D12 device on the same card, whose queue copies the frame to that swapchain and presents it.
//
// Nothing waits for work that isn't submitted yet: D3D12's queue is told to wait for the game's after the game's submission, and so is an acquire.
// The game's queue waits for D3D12's after each present with generated frames, as if they were one: the next frame's work would take the GPU from the
// interpolation, and XeSS-FG's next present blocks until that ends. The CPU waits for both devices, before it uses the textures of a frame again.

constexpr uint32_t SLOTS = 3; // Frames that Vulkan and D3D12 can be busy with
constexpr uint64_t MAX_WAIT_NS = 2'000'000'000; // For the GPU, as WaitForFence

enum Texture : uint32_t
{
   FRAME,
   DEPTH,
   MOTION_VECTORS,
   HUDLESS,
   UI,
   TEXTURE_COUNT
};

struct SharedTexture
{
   ComPtr<ID3D12Resource> resource;
   Imports::AllocatedImage image; // The same, in Vulkan
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   VkExtent2D extent = {};
};

struct Slot
{
   std::array<SharedTexture, TEXTURE_COUNT> textures;
   VkCommandPool pool = VK_NULL_HANDLE;
   VkCommandBuffer commands = VK_NULL_HANDLE;
   VkFence done = VK_NULL_HANDLE; // Vulkan's work: `rendered` is lost with the D3D12 device
   bool is_submitted = false; // With the fence
   VkFence resumed = VK_NULL_HANDLE; // The game's queue has waited for `presented`
   bool is_resuming = false; // With the fence
   ComPtr<ID3D12CommandAllocator> allocator;
   uint64_t presented = 0; // `Frames::presented`'s value once D3D12 is done with it
};

// One that both devices know
struct SharedFence
{
   ComPtr<ID3D12Fence> fence;
   Imports::Semaphore semaphore;
};

// What Vulkan's work on a swapchain's frames uses
struct Frames
{
   std::vector<Imports::AllocatedImage> images; // The game's
   std::vector<uint64_t> copied; // `rendered`'s value once each can be drawn to again
   std::array<Slot, SLOTS> slots;
   SharedFence rendered; // Vulkan's work on a frame is done: its number
   SharedFence presented; // D3D12's is: `presented_value`
};

// The process has one XeSS-FG swapchain at a time. Only compared.
std::atomic<VkDevice> active_device = VK_NULL_HANDLE;

// By its full path: with another dxgi.dll in the process its name gives that one, LOAD_LIBRARY_SEARCH_SYSTEM32 too. XeSS-FG's and XeLL's own imports are
// of that one then, but the swapchain comes from this factory.
HRESULT CreateSystemFactory(ComPtr<IDXGIFactory5>& factory)
{
   const HMODULE module = LoadLibraryW(System::Modules::GetSystemPath(L"dxgi.dll").c_str());
   const auto create = module ? reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(module, "CreateDXGIFactory1")) : nullptr;
   return create ? create(IID_PPV_ARGS(&factory)) : E_NOINTERFACE;
}

D3D12_RESOURCE_BARRIER MakeBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   return {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}};
}

VkExtent2D GetClientSize(HWND window)
{
   RECT rect = {};
   GetClientRect(window, &rect);
   return {uint32_t(rect.right), uint32_t(rect.bottom)};
}

bool AreEqual(VkExtent2D left, VkExtent2D right)
{
   return left.width == right.width && left.height == right.height;
}

class XeSSFGProvider final : public Provider
{
public:
   ~XeSSFGProvider() override
   {
      for (Frames& old : unfinished)
         Release(old, UINT64_MAX); // The game's own work is over
      Adapters::Unload(xess);
   }

   Type GetType() const override { return Type::XeSSFG; }

   std::optional<LowLatencyType> GetLowLatency() const override { return Adapters::XeSSProvider::low_latency; }

   const Capabilities& GetCapabilities() const override { return capabilities; }

   std::string FindStartObstacle(uint32_t) const override
   {
      if (System::Modules::IsWine())
         return "it needs Windows";
      const std::string missing = FindMissingLibrary(L"XeSS", L"libxess_fg.dll");
      return missing.empty() ? FindMissingLibrary(L"XeSS", L"libxell.dll") : missing;
   }

   std::span<const std::string_view> GetRefusedExtensions() const override { return OWN_SWAPCHAIN_REFUSED_EXTENSIONS; }

   std::string GetIdleReason() const override { return idle_reason; }

   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch&) override
   {
      // The queue tells the game that an image is free, also while another thread uses the game's
      Hooks::Vulkan::DeviceAdditions additions = {.extensions = {std::begin(Imports::DEVICE_EXTENSIONS), std::end(Imports::DEVICE_EXTENSIONS)}, .queues = {{}}};
      additions.features[size_t(Hooks::Vulkan::UpscalerFeature::TimelineSemaphore)] = true;
      return additions;
   }

   // It takes a D3D12 device with the SDK on it to know
   std::string FindObstacle(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance) override
   {
      const std::expected<LUID, std::string> adapter = Imports::FindAdapter(instance, physical_device);
      return adapter ? CreateD3D12(*adapter) : adapter.error();
   }

   void OnCreateDevice(const DeviceDispatch& created, std::span<const Hooks::Vulkan::AddedQueues> added) override
   {
      dispatch = &created;
      driver_wait_idle = created.device_wait_idle;
      acquire_family = added[0];
   }

   std::expected<VkSwapchainKHR, std::string> CreateSwapchain(const VkSwapchainCreateInfoKHR& info, HWND game_window) override
   {
      if (failed)
         return std::unexpected(failure + ": restart the game");
      // That one is the driver's, and a window can't have a swapchain of DXGI's beside it
      if (info.oldSwapchain != VK_NULL_HANDLE)
         return std::unexpected("it can't replace the game's swapchain: restart the game");
      VkDevice expected = VK_NULL_HANDLE;
      if (!active_device.compare_exchange_strong(expected, dispatch->device))
         return std::unexpected("another Vulkan device uses it");
      has_swapchain = true;
      if (std::string error = Create(info, game_window); !error.empty())
      {
         DestroySwapchain();
         return std::unexpected(std::move(error));
      }
      return reinterpret_cast<VkSwapchainKHR>(handles.emplace_back(std::make_unique<std::byte>()).get());
   }

   void DestroySwapchain() override
   {
      if (!std::exchange(has_swapchain, false))
         return;
      TurnOff();
      if (acquire_queue)
      {
         const std::scoped_lock lock(acquire_mutex);
         dispatch->functions.QueueWaitIdle(acquire_queue);
      }
      swapchain.Reset();
      if (!Adapters::Unload(xess))
         Fail("its swapchain couldn't be destroyed", E_FAIL);
      std::erase_if(unfinished, [&](Frames& old) { return Release(old, 0); });
      if (!Release(frames, MAX_WAIT_NS))
      {
         Log::Warning("FG XeSS-FG: the GPU isn't done with the last frames, they stay until it is");
         unfinished.push_back(std::move(frames));
      }
      frames = {};
      free_images.clear();
      list.Reset();
      last_frame = 0;
      active_device = VK_NULL_HANDLE;
   }

   VkImageLayout GetPresentLayout() const override { return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; }

   VkResult GetImages(uint32_t* count, VkImage* result) override { return ListImages(frames.images, count, result); }

   VkResult Acquire(uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) override
   {
      // A present is the first to tell: some games only take it from there, and others only from here
      if (told_out_of_date && (failed || IsResized()))
         return VK_ERROR_OUT_OF_DATE_KHR;
      if (free_images.empty())
         return timeout == 0 ? VK_NOT_READY : VK_TIMEOUT; // Only a present frees one, and the game can't make one meanwhile
      const uint32_t image = free_images.front();
      const VkTimelineSemaphoreSubmitInfo timeline = {
         .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &frames.copied[image]};
      constexpr VkPipelineStageFlags STAGE = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .pNext = &timeline,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &frames.rendered.semaphore.handle,
         .pWaitDstStageMask = &STAGE,
         .signalSemaphoreCount = semaphore ? 1u : 0u,
         .pSignalSemaphores = &semaphore};
      const std::scoped_lock lock(acquire_mutex);
      const VkResult result = dispatch->functions.QueueSubmit(acquire_queue, 1, &submit, fence);
      if (result == VK_SUCCESS)
      {
         *index = image;
         free_images.pop_front();
      }
      return result;
   }

   VkResult Present(VkQueue queue, const VkPresentInfoKHR& present) override
   {
      is_presented = generates = false;
      const uint64_t frame = last_frame + 1;
      Slot& slot = frames.slots[frame % SLOTS];
      const uint32_t image = present.pImageIndices[0];
      const bool is_free = IsFree(slot, MAX_WAIT_NS);
      std::vector<SharedCopy> copies;
      if (is_free && !failed && WaitForPresent(slot))
         copies = PrepareCopies(slot, frames.images[image].handle);
      if (!copies.empty() && !Record(slot, copies))
      {
         Fail("its commands couldn't be recorded", E_OUTOFMEMORY);
         copies.clear();
      }
      const VkResult submitted = Submit(queue, present, is_free ? &slot : nullptr, !copies.empty(), frame);
      if (submitted != VK_SUCCESS)
         return submitted;
      last_frame = frames.copied[image] = frame;
      free_images.push_back(image);
      if (!copies.empty())
      {
         if (const HRESULT result = PresentInD3D12(slot, frame); FAILED(result))
            Fail("a present failed", result);
         else if (generates)
         {
            if (const VkResult resumed = ResumeAfterPresent(queue, slot); resumed != VK_SUCCESS)
               return resumed;
         }
      }
      told_out_of_date = failed || IsResized();
      return told_out_of_date ? VK_ERROR_OUT_OF_DATE_KHR : VK_SUCCESS;
   }

   void SetHdrMetadata(const VkHdrMetadataEXT& metadata) override
   {
      ComPtr<IDXGISwapChain4> swapchain_4;
      if (!is_hdr || FAILED(swapchain.As(&swapchain_4)))
         return;
      const auto get_chromaticity = [](float value) { return UINT16(std::clamp(value, 0.f, 1.f) * 50000.f + 0.5f); };
      const auto get_nits = [](float value, float scale, float max) { return std::clamp(value, 0.f, max) * scale + 0.5f; };
      DXGI_HDR_METADATA_HDR10 hdr10 = {
         .RedPrimary = {get_chromaticity(metadata.displayPrimaryRed.x), get_chromaticity(metadata.displayPrimaryRed.y)},
         .GreenPrimary = {get_chromaticity(metadata.displayPrimaryGreen.x), get_chromaticity(metadata.displayPrimaryGreen.y)},
         .BluePrimary = {get_chromaticity(metadata.displayPrimaryBlue.x), get_chromaticity(metadata.displayPrimaryBlue.y)},
         .WhitePoint = {get_chromaticity(metadata.whitePoint.x), get_chromaticity(metadata.whitePoint.y)},
         .MaxMasteringLuminance = UINT(get_nits(metadata.maxLuminance, 1.f, 10000.f)),
         .MinMasteringLuminance = UINT(get_nits(metadata.minLuminance, 10000.f, 6.f)), // In 0.0001 nits
         .MaxContentLightLevel = UINT16(get_nits(metadata.maxContentLightLevel, 1.f, 10000.f)),
         .MaxFrameAverageLightLevel = UINT16(get_nits(metadata.maxFrameAverageLightLevel, 1.f, 10000.f)),
      };
      if (const HRESULT result = swapchain_4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(hdr10), &hdr10); FAILED(result))
         Log::Warning("FG XeSS-FG: the HDR metadata was refused (0x{:08X})", uint32_t(result));
   }

   VkResult WaitIdle() override
   {
      const std::scoped_lock lock(acquire_mutex);
      return Hooks::Vulkan::WaitIdle(*dispatch, driver_wait_idle);
   }

   bool BeginFrame(const FrameRequest& frame) override
   {
      request.emplace(frame);
      if (failed)
         return false; // With the reason it has
      idle_reason.clear();
      if (!frame.config.generate)
         return false;
      for (const auto& [name, image] : {std::pair("depth", &frame.inputs.depth), std::pair("motion vectors", &frame.inputs.motion_vectors)})
      {
         if (GetSharedFormat(image->format) != DXGI_FORMAT_UNKNOWN)
            continue;
         idle_reason = std::format("D3D12 can't share the {} (VkFormat {})", name, int32_t(image->format));
         request->config.generate = false;
      }
      return request->config.generate;
   }

   PresentResult EndFrame(uint64_t frame_id) override
   {
      request.reset();
      if (!is_presented)
         return {.generating = false};
      const Adapters::PresentResult result = Adapters::FinishFrame(xess, frame_id);
      return {.frames = result.frames, .generating = generates && result.generating};
   }

   void StartFrame(uint64_t frame_id) override
   {
      const std::scoped_lock lock(start_mutex);
      if (is_presented)
         D3D12::XeLL::Sleep(xess.xell, frame_id);
   }

   bool TurnOff() override
   {
      if (!xess.state.handle)
         return true;
      const bool turned_off = Adapters::Suspend(xess);
      return Drain() && turned_off;
   }

private:
   // ---- D3D12 ----

   // With the SDK loaded, for the next swapchain. The error, empty when it's there.
   std::string CreateD3D12(const LUID& adapter)
   {
      if (!device)
      {
         ComPtr<IDXGIAdapter1> found;
         HRESULT result = CreateSystemFactory(factory);
         if (SUCCEEDED(result))
            result = factory->EnumAdapterByLuid(adapter, IID_PPV_ARGS(&found));
         if (SUCCEEDED(result))
            result = Hooks::CreateInteropDevice(found.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
         constexpr D3D12_COMMAND_QUEUE_DESC QUEUE = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
         if (SUCCEEDED(result))
            result = device->CreateCommandQueue(&QUEUE, IID_PPV_ARGS(&queue_12));
         if (FAILED(result))
         {
            device.Reset();
            return std::format("the card has no D3D12 device for it (0x{:08X})", uint32_t(result));
         }
         queue_12->SetName(L"Luma XeSS-FG");
      }
      if (xess.state.handle && !xess.state.has_swapchain)
         return {};
      const std::optional<Capabilities> loaded = Adapters::Load(xess, device.Get());
      if (!loaded)
         return "the card or its driver can't run it";
      capabilities = *loaded;
      return {};
   }

   template <typename Object>
   Imports::Handle Share(Object* object)
   {
      HANDLE handle = nullptr;
      device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &handle);
      return Imports::Handle(handle);
   }

   std::string Create(const VkSwapchainCreateInfoKHR& info, HWND game_window)
   {
      const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch->physical_device);
      if (!instance || !dispatch->textures)
         return "Luma has no textures on the device";
      const std::expected<LUID, std::string> adapter = Imports::GetAdapter(*instance, *dispatch);
      if (!adapter)
         return adapter.error();
      if (std::string error = CreateD3D12(*adapter); !error.empty())
         return error;
      window = game_window;
      client_size = GetClientSize(window);
      extent = info.imageExtent;
      format = info.imageFormat;
      is_hdr = info.imageColorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT;
      const DXGI_FORMAT shared_format = GetSharedFormat(format);
      // DXGI's flip model has these
      constexpr std::array SDR_FORMATS = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM};
      if (is_hdr ? shared_format != DXGI_FORMAT_R10G10B10A2_UNORM : info.imageColorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR || !std::ranges::contains(SDR_FORMATS, shared_format))
         return std::format("it can't present VkFormat {} in color space {}", int32_t(format), int32_t(info.imageColorSpace));
      if (!Imports::CanImport(*instance, dispatch->physical_device, GetSharedImageDesc(shared_format, extent)))
         return std::format("D3D12 can't share images of {}x{} (VkFormat {})", extent.width, extent.height, int32_t(format));
      owner = Resources::Database::Vulkan::GetOwner(*dispatch);
      // Luma's composition and the present are both of the graphics queue. The slots have copies of their own.
      auto images = CreateGameImages(owner, info, {dispatch->graphics_queue_family, dispatch->graphics_queue_family});
      if (!images)
         return std::move(images.error());
      frames.images = std::move(*images);
      frames.copied.resize(frames.images.size());
      free_images.assign_range(std::views::iota(0u, uint32_t(frames.images.size())));
      if (const HRESULT result = CreateObjects(); FAILED(result))
         return std::format("its commands couldn't be made (0x{:08X})", uint32_t(result));
      if (const HRESULT result = CreateD3D12Swapchain(info, shared_format); FAILED(result))
         return std::format("its D3D12 swapchain wasn't made (0x{:08X})", uint32_t(result));
      told_out_of_date = false;
      return {};
   }

   HRESULT CreateObjects()
   {
      if (!acquire_queue)
      {
         acquire_queue = Hooks::Vulkan::GetQueue(*dispatch, acquire_family);
      }
      HRESULT result = S_OK;
      presented_value = 0; // The fence is a new one
      for (SharedFence* const shared : {&frames.rendered, &frames.presented})
      {
         if (result = device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared->fence)); FAILED(result))
            return result;
         auto semaphore = Imports::ImportFence(owner, Share(shared->fence.Get()));
         if (!semaphore)
         {
            Log::Error("FG XeSS-FG: D3D12's fence couldn't be imported ({}, {})", semaphore.error().step, int32_t(semaphore.error().result));
            return E_FAIL;
         }
         shared->semaphore = std::move(*semaphore);
      }
      for (Slot& slot : frames.slots)
      {
         constexpr VkFenceCreateInfo FENCE = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
         if (Hooks::Vulkan::CreateCommandBuffer(*dispatch, dispatch->graphics_queue_family, slot.pool, slot.commands) != VK_SUCCESS ||
            dispatch->functions.CreateFence(dispatch->device, &FENCE, nullptr, &slot.done) != VK_SUCCESS ||
            dispatch->functions.CreateFence(dispatch->device, &FENCE, nullptr, &slot.resumed) != VK_SUCCESS)
            return E_OUTOFMEMORY;
         if (result = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator)); FAILED(result))
            return result;
      }
      result = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames.slots[0].allocator.Get(), nullptr, IID_PPV_ARGS(&list));
      return SUCCEEDED(result) ? list->Close() : result;
   }

   HRESULT CreateD3D12Swapchain(const VkSwapchainCreateInfoKHR& info, DXGI_FORMAT buffer_format)
   {
      BOOL can_tear = FALSE;
      factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &can_tear, sizeof(can_tear));
      const VkPresentModeKHR mode = info.presentMode;
      sync_interval = mode == VK_PRESENT_MODE_FIFO_KHR || mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? 1 : 0;
      present_flags = mode == VK_PRESENT_MODE_IMMEDIATE_KHR && can_tear ? DXGI_PRESENT_ALLOW_TEARING : 0;
      const DXGI_SWAP_CHAIN_DESC1 desc = {.Width = extent.width,
         .Height = extent.height,
         .Format = buffer_format,
         .SampleDesc = {.Count = 1},
         .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
         .BufferCount = std::clamp(info.minImageCount, 2u, uint32_t(DXGI_MAX_SWAP_CHAIN_BUFFERS)),
         .Scaling = DXGI_SCALING_STRETCH,
         .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
         .AlphaMode = DXGI_ALPHA_MODE_IGNORE,
         .Flags = can_tear ? UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u};
      auto created = Adapters::CreateSwapchain(xess, {.factory = factory.Get(), .queue = queue_12.Get(), .window = window, .desc = &desc});
      if (!created)
         return created.error();
      if (const HRESULT result = created->As(&swapchain); FAILED(result))
         return result;
      // Alt+Enter is the game's
      factory->MakeWindowAssociation(window, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
      return swapchain->SetColorSpace1(is_hdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
   }

   // The game's next swapchain is the driver's
   void Fail(const char* what, HRESULT result)
   {
      const HRESULT removed = device->GetDeviceRemovedReason();
      Log::Error("FG XeSS-FG: {} (0x{:08X}, the device 0x{:08X})", what, uint32_t(result), uint32_t(removed));
      if (std::exchange(failed, true))
         return; // The first one is the cause
      failure = FAILED(removed) ? std::format("{}, its D3D12 device was lost", what) : what;
      idle_reason = std::format("It's off: {}", what);
   }

   // Whether Vulkan is done with it
   bool IsFree(const Slot& slot, uint64_t timeout_ns) const
   {
      const auto is_over = [&](VkFence fence) { return Hooks::Vulkan::IsOver(dispatch->functions, dispatch->device, fence, timeout_ns); };
      return (!slot.is_submitted || is_over(slot.done)) && (!slot.is_resuming || is_over(slot.resumed));
   }

   // Whether they're gone: not while the GPU works with them
   bool Release(Frames& old, uint64_t timeout_ns)
   {
      const Hooks::Vulkan::DeviceFunctions& functions = dispatch->functions;
      if (!std::ranges::all_of(old.slots, [&](const Slot& slot) { return IsFree(slot, timeout_ns); }))
         return false;
      for (const Slot& slot : old.slots)
      {
         functions.DestroyCommandPool(dispatch->device, slot.pool, nullptr);
         functions.DestroyFence(dispatch->device, slot.done, nullptr);
         functions.DestroyFence(dispatch->device, slot.resumed, nullptr);
      }
      old = {};
      return true;
   }

   // Both devices' work on the frames so far
   bool Drain()
   {
      if (!frames.rendered.fence || last_frame == 0)
         return true;
      HRESULT result = Display::D3D12::WaitForFence(frames.rendered.fence.Get(), last_frame, fence_event.Get());
      // D3D12 would wait forever for a Vulkan device that is lost
      if (result == HRESULT_FROM_WIN32(WAIT_TIMEOUT))
         frames.rendered.fence->Signal(last_frame);
      const uint64_t tail = ++presented_value;
      if (const HRESULT signaled = queue_12->Signal(frames.presented.fence.Get(), tail); FAILED(signaled))
         return false;
      const HRESULT drained = Display::D3D12::WaitForFence(frames.presented.fence.Get(), tail, fence_event.Get());
      return SUCCEEDED(result) && SUCCEEDED(drained);
   }

   // ---- Present ----

   bool IsResized() const { return !AreEqual(GetClientSize(window), client_size); } // DXGI stretches the images and tells nothing

   bool WaitForPresent(const Slot& slot)
   {
      const HRESULT result = Display::D3D12::WaitForFence(frames.presented.fence.Get(), slot.presented, fence_event.Get());
      if (FAILED(result))
         Fail("a frame didn't end", result);
      return SUCCEEDED(result);
   }

   // The slot's, made again when the source is another one. Both devices are done with it.
   bool UpdateTexture(SharedTexture& texture, VkFormat source_format, VkExtent2D size)
   {
      const DXGI_FORMAT wanted = GetSharedFormat(source_format);
      if (texture.resource && texture.format == wanted && AreEqual(texture.extent, size))
         return true;
      texture = {};
      constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
         .Width = size.width,
         .Height = size.height,
         .DepthOrArraySize = 1,
         .MipLevels = 1,
         .Format = wanted,
         .SampleDesc = {.Count = 1},
         .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      const HRESULT result = wanted == DXGI_FORMAT_UNKNOWN ? E_INVALIDARG : device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture.resource));
      if (FAILED(result))
      {
         Log::Error("FG XeSS-FG: D3D12 refused a shared {}x{} texture (format {}, 0x{:08X})", size.width, size.height, int(wanted), uint32_t(result));
         return false;
      }
      auto image = Imports::ImportImage(owner, Share(texture.resource.Get()), GetSharedImageDesc(wanted, size));
      if (!image)
      {
         Log::Error("FG XeSS-FG: a shared {}x{} texture couldn't be imported (format {}, {}, {})", size.width, size.height, int(wanted), image.error().step, int32_t(image.error().result));
         texture = {};
         return false;
      }
      texture.image = std::move(*image);
      texture.format = wanted;
      texture.extent = size;
      return true;
   }

   // Empty when the frame can't be shared
   std::vector<SharedCopy> PrepareCopies(Slot& slot, VkImage frame)
   {
      has_texture = {};
      if (!UpdateTexture(slot.textures[FRAME], format, extent))
      {
         Fail("its textures couldn't be made", E_OUTOFMEMORY);
         return {};
      }
      std::vector<SharedCopy> copies = {{frame, GetPresentLayout(), slot.textures[FRAME].image.handle, extent}};
      if (!request->config.generate)
      {
         // About 200 MB in 4K. They stay for a menu's frames.
         if (!ShouldGenerate() || !MatchesSelection(GetType(), GetProvider()))
         {
            for (SharedTexture& input : std::span(slot.textures).subspan(DEPTH))
               input = {};
         }
         return copies;
      }
      const auto add = [&](Texture texture, const Image& image) {
         const VkExtent2D size = {image.extent.width, image.extent.height};
         if (!image || !(image.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || GetSharedFormat(image.format) == DXGI_FORMAT_UNKNOWN || !UpdateTexture(slot.textures[texture], image.format, size))
            return;
         copies.push_back({image.image, Resources::Allocator::Vulkan::REST_LAYOUT, slot.textures[texture].image.handle, size});
         has_texture[texture] = true;
      };
      const FrameInputs& inputs = request->inputs;
      add(DEPTH, inputs.depth);
      add(MOTION_VECTORS, inputs.motion_vectors);
      add(HUDLESS, inputs.hudless);
      if (AreEqual({inputs.ui.extent.width, inputs.ui.extent.height}, extent))
         add(UI, inputs.ui);
      return copies;
   }

   bool Record(const Slot& slot, std::span<const SharedCopy> copies)
   {
      const Hooks::Vulkan::DeviceFunctions& functions = dispatch->functions;
      constexpr VkCommandBufferBeginInfo BEGIN = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      if (functions.BeginCommandBuffer(slot.commands, &BEGIN) != VK_SUCCESS)
         return false;
      CopyToShared(functions, slot.commands, dispatch->graphics_queue_family, copies);
      return functions.EndCommandBuffer(slot.commands) == VK_SUCCESS;
   }

   // In place of the driver's present: it waits for the game's semaphores, whatever is shown. Null `slot`: Vulkan isn't done with it.
   VkResult Submit(VkQueue queue, const VkPresentInfoKHR& present, Slot* slot, bool copies, uint64_t frame)
   {
      if (slot)
      {
         slot->is_submitted = false;
         if (const VkResult result = dispatch->functions.ResetFences(dispatch->device, 1, &slot->done); result != VK_SUCCESS)
            return result;
      }
      const VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &frame};
      const std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .pNext = &timeline,
         .waitSemaphoreCount = present.waitSemaphoreCount,
         .pWaitSemaphores = present.pWaitSemaphores,
         .pWaitDstStageMask = stages.data(),
         .commandBufferCount = copies ? 1u : 0u,
         .pCommandBuffers = copies ? &slot->commands : nullptr,
         .signalSemaphoreCount = 1,
         .pSignalSemaphores = &frames.rendered.semaphore.handle};
      const Hooks::Vulkan::QueueCall call(*dispatch, queue);
      const VkResult result = dispatch->functions.QueueSubmit(queue, 1, &submit, slot ? slot->done : VK_NULL_HANDLE);
      if (slot)
         slot->is_submitted = result == VK_SUCCESS;
      return result;
   }

   // The game's queue does no more work until D3D12 is done with the frame
   VkResult ResumeAfterPresent(VkQueue queue, Slot& slot)
   {
      slot.is_resuming = false;
      if (const VkResult result = dispatch->functions.ResetFences(dispatch->device, 1, &slot.resumed); result != VK_SUCCESS)
         return result;
      const VkTimelineSemaphoreSubmitInfo timeline = {
         .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &slot.presented};
      constexpr VkPipelineStageFlags STAGE = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .pNext = &timeline,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &frames.presented.semaphore.handle,
         .pWaitDstStageMask = &STAGE};
      const Hooks::Vulkan::QueueCall call(*dispatch, queue);
      const VkResult result = dispatch->functions.QueueSubmit(queue, 1, &submit, slot.resumed);
      slot.is_resuming = result == VK_SUCCESS;
      return result;
   }

   // After the submission that signals `frame`
   HRESULT PresentInD3D12(Slot& slot, uint64_t frame)
   {
      ComPtr<ID3D12Resource> buffer;
      HRESULT result = queue_12->Wait(frames.rendered.fence.Get(), frame);
      if (SUCCEEDED(result))
         result = slot.allocator->Reset();
      if (SUCCEEDED(result))
         result = list->Reset(slot.allocator.Get(), nullptr);
      if (SUCCEEDED(result))
         result = swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer));
      if (FAILED(result))
         return result;
      ID3D12Resource* const source = slot.textures[FRAME].resource.Get();
      std::array barriers = {MakeBarrier(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE), MakeBarrier(buffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
      list->ResourceBarrier(UINT(barriers.size()), barriers.data());
      list->CopyResource(buffer.Get(), source);
      for (D3D12_RESOURCE_BARRIER& barrier : barriers)
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      list->ResourceBarrier(UINT(barriers.size()), barriers.data());
      const auto get = [&](Texture texture) { return has_texture[texture] ? slot.textures[texture].resource.Get() : nullptr; };
      const D3D12::FrameInputs inputs = {.command_list = list.Get(),
         .constants = request->inputs.constants,
         .depth = get(DEPTH),
         .motion_vectors = get(MOTION_VECTORS),
         .hudless = get(HUDLESS),
         .ui = get(UI),
         .hdr = is_hdr};
      std::unique_lock lock(start_mutex, std::defer_lock);
      if (xess.xell.applied_mode != request->low_latency || xess.xell.applied_interval_us != request->config.GetOutputIntervalUs())
         lock.lock(); // XeLL gets a new mode, which the game's thread can be sleeping by
      generates = Adapters::BeginFrame(xess, {.config = request->config, .inputs = inputs, .queue = queue_12.Get(), .frame_id = request->frame_id, .low_latency = request->low_latency, .idle_reason = request->idle_reason});
      if (lock)
         lock.unlock();
      if (result = list->Close(); FAILED(result))
         return result;
      ID3D12CommandList* const lists[] = {list.Get()};
      queue_12->ExecuteCommandLists(1, lists);
      const HRESULT shown = swapchain->Present(sync_interval, present_flags); // Also a success when nobody can see the window
      slot.presented = ++presented_value;
      result = queue_12->Signal(frames.presented.fence.Get(), slot.presented);
      is_presented = SUCCEEDED(shown) && SUCCEEDED(result);
      return FAILED(shown) ? shown : result;
   }

   Capabilities capabilities;
   const DeviceDispatch* dispatch = nullptr; // It has the provider
   PFN_vkDeviceWaitIdle driver_wait_idle = nullptr;
   Hooks::Vulkan::AddedQueues acquire_family;
   VkQueue acquire_queue = VK_NULL_HANDLE;
   std::mutex acquire_mutex; // Of its calls. Innermost, but for the game's vkDeviceWaitIdle.
   std::vector<std::unique_ptr<std::byte>> handles; // The swapchains' so far: the game can destroy an old one once it has the next, so none is used twice
   bool failed = false; // For good
   bool has_swapchain = false;

   // For as long as the Vulkan device
   ComPtr<IDXGIFactory5> factory;
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue_12;
   // Without one the waits poll, up to 16 ms late
   Microsoft::WRL::Wrappers::Event fence_event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
   Adapters::XeSSProvider xess;
   std::vector<Frames> unfinished; // Of old swapchains, with Vulkan's work that didn't end in time

   // ---- The swapchain's ----
   HWND window = nullptr;
   VkExtent2D client_size = {}; // The window's then
   VkExtent2D extent = {};
   VkFormat format = VK_FORMAT_UNDEFINED;
   bool is_hdr = false;
   UINT sync_interval = 0;
   UINT present_flags = 0;
   std::shared_ptr<Imports::Owner> owner;
   ComPtr<IDXGISwapChain3> swapchain;
   Frames frames;
   std::deque<uint32_t> free_images; // The one presented first is the first
   ComPtr<ID3D12GraphicsCommandList> list;
   uint64_t presented_value = 0;
   uint64_t last_frame = 0;
   bool told_out_of_date = false; // By a present

   // ---- The present's ----
   std::optional<FrameRequest> request;
   std::array<bool, TEXTURE_COUNT> has_texture = {}; // The slot's, of this frame
   bool generates = false;
   std::atomic<bool> is_presented = false; // StartFrame can be on another thread
   std::mutex start_mutex; // Held while XeLL sleeps: the presents only take it for a new mode
   std::string idle_reason;
   std::string failure; // Why it `failed`, for the next swapchain
};
} // namespace
#endif

std::unique_ptr<Provider> CreateXeSSFG()
{
#if defined(LUMA_USE_XESS_FG) && LUMA_USE_XESS_FG
   return std::make_unique<XeSSFGProvider>();
#else
   return nullptr;
#endif
}
} // namespace Luma::Effects::FG::Vulkan
