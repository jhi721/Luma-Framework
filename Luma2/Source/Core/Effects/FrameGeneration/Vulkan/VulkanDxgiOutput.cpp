#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

#include <wrl/event.h>

#include "Display/D3D12/D3D12Fence.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanD3D12Output.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanSharedImages.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanImports.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "System/Modules.hpp"

namespace Luma::Effects::FG::Vulkan {
namespace {
namespace Imports = Resources::Imports::Vulkan;
using Microsoft::WRL::ComPtr;

// Presents what Luma composes through a D3D12 swapchain, without generating anything: NVIDIA's driver breaks HDR in the swapchains of an app whose engine is
// "DXVK". The swapchain's images are D3D12 textures that Vulkan draws to, so all it takes is one copy to the back buffer.
//
// Two fences order the devices: `drawn` has a frame's number once Vulkan is done with it, for which D3D12's queue waits, and `copied` once D3D12 is, for
// which the next acquire of the image waits. No wait of the CPU is without an end: a present that never gets to the display costs a frame, not the game.

constexpr uint64_t MAX_WAIT_NS = 2'000'000'000; // For the GPU, as WaitForFence
constexpr DWORD MAX_DISPLAY_WAIT_MS = 1000;
constexpr uint32_t MAX_FAILURES = 3; // Each gets another D3D12 device

struct SharedImage
{
   ComPtr<ID3D12Resource> resource;
   Imports::AllocatedImage image; // The same, in Vulkan
   uint64_t copied = 0; // `Frames::copied`'s value once it can be drawn to again
};

// What a frame's commands use
struct Slot
{
   VkCommandPool pool = VK_NULL_HANDLE;
   VkCommandBuffer commands = VK_NULL_HANDLE;
   VkFence done = VK_NULL_HANDLE; // Vulkan's work: `drawn` is lost with the D3D12 device
   bool is_submitted = false; // With the fence
   ComPtr<ID3D12CommandAllocator> allocator;
   uint64_t copied = 0; // `Frames::copied`'s value once D3D12 is done with it
};

struct Frames
{
   std::vector<SharedImage> images;
   std::array<Slot, 4> slots;
   SharedFence drawn;
   SharedFence copied;
};

class DxgiOutput final : public Provider
{
public:
   ~DxgiOutput() override
   {
      for (Frames& old : unfinished)
         Release(old, UINT64_MAX); // The game's own work is over
   }

   Type GetType() const override { return Type::Count; }

   bool Generates() const override { return false; }

   std::optional<LowLatencyType> GetLowLatency() const override { return std::nullopt; }

   const Capabilities& GetCapabilities() const override { return capabilities; }

   std::string FindStartObstacle(uint32_t) const override { return System::Modules::IsWine() ? "it needs Windows" : ""; }

   std::span<const std::string_view> GetRefusedExtensions() const override { return OWN_SWAPCHAIN_REFUSED_EXTENSIONS; }

   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch&) override
   {
      // The queue tells the game that an image is free, also while another thread uses the game's
      Hooks::Vulkan::DeviceAdditions additions = {.extensions = {std::begin(Imports::DEVICE_EXTENSIONS), std::end(Imports::DEVICE_EXTENSIONS)}, .queues = {{}}};
      additions.features[size_t(Hooks::Vulkan::UpscalerFeature::TimelineSemaphore)] = true;
      return additions;
   }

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
      if (failures >= MAX_FAILURES)
         return std::unexpected(failure + ": restart the game");
      // That one is the driver's, and a window can't have a swapchain of DXGI's beside it
      if (info.oldSwapchain != VK_NULL_HANDLE)
         return std::unexpected("it can't replace the game's swapchain: restart the game");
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
      Drain();
      if (acquire_queue)
      {
         const std::scoped_lock lock(acquire_mutex);
         dispatch->functions.QueueWaitIdle(acquire_queue);
      }
      swapchain.Reset();
      display_ready.Close();
      std::erase_if(unfinished, [&](Frames& old) { return Release(old, 0); });
      if (!Release(frames, MAX_WAIT_NS))
      {
         Log::Warning("DXGI output: the GPU isn't done with the last frames, they stay until it is");
         unfinished.push_back(std::move(frames));
      }
      frames = {};
      free_images.clear();
      list.Reset();
      last_frame = last_copied = 0;
      if (std::exchange(failed, false))
         objects = {};
   }

   VkImageLayout GetPresentLayout() const override { return VK_IMAGE_LAYOUT_GENERAL; } // The one GiveImages takes

   VkResult GetImages(uint32_t* count, VkImage* result) override
   {
      const uint32_t all = uint32_t(frames.images.size());
      const uint32_t given = (result ? std::min(*count, all) : all);
      for (uint32_t i = 0; result && i < given; i++)
         result[i] = frames.images[i].image.handle;
      *count = given;
      return given < all ? VK_INCOMPLETE : VK_SUCCESS;
   }

   VkResult Acquire(uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) override
   {
      // A present is the first to tell: some games only take it from there, and others only from here
      if (told_out_of_date && (failed || IsResized()))
         return VK_ERROR_OUT_OF_DATE_KHR;
      if (free_images.empty())
         return timeout == 0 ? VK_NOT_READY : VK_TIMEOUT; // Only a present frees one, and the game can't make one meanwhile
      if (const VkResult result = WaitForDisplay(timeout); result != VK_SUCCESS)
         return result;
      const uint32_t image = free_images.front();
      const std::scoped_lock lock(acquire_mutex);
      const VkResult result = SubmitAcquire(*dispatch, acquire_queue, frames.copied.semaphore.handle, frames.images[image].copied, semaphore, fence);
      if (result == VK_SUCCESS)
      {
         *index = image;
         free_images.pop_front();
      }
      return result;
   }

   VkResult Present(VkQueue queue, const VkPresentInfoKHR& present) override
   {
      const uint64_t frame = last_frame + 1;
      const uint32_t index = present.pImageIndices[0];
      SharedImage& image = frames.images[index];
      Slot& slot = frames.slots[frame % frames.slots.size()];
      const bool is_free = IsFree(slot, MAX_WAIT_NS);
      const bool shows = is_free && !failed && WaitForCopy(slot) && Record(slot, image);
      if (is_free)
      {
         slot.is_submitted = false;
         if (const VkResult result = dispatch->functions.ResetFences(dispatch->device, 1, &slot.done); result != VK_SUCCESS)
            return result;
      }
      const VkResult submitted =
         SubmitPresent(*dispatch, queue, present, shows ? slot.commands : VK_NULL_HANDLE, frames.drawn.semaphore.handle, frame, is_free ? slot.done : VK_NULL_HANDLE);
      if (submitted != VK_SUCCESS)
         return submitted;
      slot.is_submitted |= is_free;
      last_frame = frame;
      free_images.push_back(index);
      if (shows)
      {
         if (const HRESULT result = PresentInD3D12(slot, image, frame); FAILED(result))
            Fail("a present failed", result);
      }
      told_out_of_date = failed || IsResized();
      return told_out_of_date ? VK_ERROR_OUT_OF_DATE_KHR : VK_SUCCESS;
   }

   void SetHdrMetadata(const VkHdrMetadataEXT& metadata) override
   {
      ComPtr<IDXGISwapChain4> swapchain_4;
      if (color_space != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 || FAILED(swapchain.As(&swapchain_4)))
         return;
      DXGI_HDR_METADATA_HDR10 hdr10 = GetHdr10Metadata(metadata);
      if (const HRESULT result = swapchain_4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(hdr10), &hdr10); FAILED(result))
         Log::Warning("DXGI output: the HDR metadata was refused (0x{:08X})", uint32_t(result));
   }

   VkResult WaitIdle() override
   {
      const std::scoped_lock lock(acquire_mutex);
      return Hooks::Vulkan::WaitIdle(*dispatch, driver_wait_idle);
   }

   bool BeginFrame(const FrameRequest&) override { return false; }

   PresentResult EndFrame(uint64_t) override { return {.generating = false}; }

   bool TurnOff() override { return Drain(); }

private:
   // The error, empty when it's there
   std::string CreateD3D12(const LUID& adapter)
   {
      const HRESULT result = objects.device ? S_OK : CreateD3D12Objects(adapter, L"Luma DXGI output", objects);
      return FAILED(result) ? std::format("the card has no D3D12 device for it (0x{:08X})", uint32_t(result)) : std::string();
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
      const DXGI_FORMAT format = GetSharedFormat(info.imageFormat);
      const std::optional<DXGI_COLOR_SPACE_TYPE> found = FindColorSpace(info.imageColorSpace, format);
      if (!found)
         return std::format("it can't present VkFormat {} in color space {}", int32_t(info.imageFormat), int32_t(info.imageColorSpace));
      color_space = *found;
      owner = Resources::Database::Vulkan::GetOwner(*dispatch);
      if (std::string error = CreateImages(info, format, *instance); !error.empty())
         return error;
      if (const HRESULT result = CreateObjects(); FAILED(result))
         return std::format("its commands couldn't be made (0x{:08X})", uint32_t(result));
      if (const HRESULT result = CreateD3D12Swapchain(info, format); FAILED(result))
         return std::format("its D3D12 swapchain wasn't made (0x{:08X})", uint32_t(result));
      told_out_of_date = false;
      return {};
   }

   // Of what DXGI's flip model can present
   static std::optional<DXGI_COLOR_SPACE_TYPE> FindColorSpace(VkColorSpaceKHR wanted, DXGI_FORMAT format)
   {
      constexpr std::array SDR_FORMATS = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM};
      if (wanted == VK_COLOR_SPACE_HDR10_ST2084_EXT && format == DXGI_FORMAT_R10G10B10A2_UNORM)
         return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
      if (wanted == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && format == DXGI_FORMAT_R16G16B16A16_FLOAT)
         return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
      if (wanted == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR && std::ranges::contains(SDR_FORMATS, format))
         return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
      return std::nullopt;
   }

   // As many as asked for, but at least two, as CreateGameImages
   std::string CreateImages(const VkSwapchainCreateInfoKHR& info, DXGI_FORMAT format, const Hooks::Vulkan::InstanceDispatch& instance)
   {
      Imports::ImageDesc shared = GetSharedImageDesc(format, info.imageExtent);
      shared.usage = info.imageUsage;
      if (!Imports::CanImport(instance, dispatch->physical_device, shared))
         return std::format("D3D12 can't share images of {}x{} (VkFormat {})", info.imageExtent.width, info.imageExtent.height, int32_t(info.imageFormat));
      constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
         .Width = info.imageExtent.width,
         .Height = info.imageExtent.height,
         .DepthOrArraySize = 1,
         .MipLevels = 1,
         .Format = format,
         .SampleDesc = {.Count = 1},
         .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      for (uint32_t i = 0; i < std::max(info.minImageCount, 2u); i++)
      {
         SharedImage& made = frames.images.emplace_back();
         if (const HRESULT result = objects.device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&made.resource)); FAILED(result))
            return std::format("D3D12 refused a shared {}x{} texture (0x{:08X})", desc.Width, desc.Height, uint32_t(result));
         auto image = Imports::ImportImage(owner, Share(objects.device.Get(), made.resource.Get()), shared);
         if (!image)
            return std::format("a shared texture couldn't be imported ({}, {})", image.error().step, int32_t(image.error().result));
         made.image = std::move(*image);
      }
      free_images.assign_range(std::views::iota(0u, uint32_t(frames.images.size())));
      return {};
   }

   HRESULT CreateObjects()
   {
      if (!acquire_queue)
      {
         acquire_queue = Hooks::Vulkan::GetQueue(*dispatch, acquire_family);
      }
      for (SharedFence* const shared : {&frames.drawn, &frames.copied})
      {
         if (const HRESULT result = CreateSharedFence(owner, objects.device.Get(), *shared); FAILED(result))
            return result;
      }
      for (Slot& slot : frames.slots)
      {
         constexpr VkFenceCreateInfo FENCE = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
         if (Hooks::Vulkan::CreateCommandBuffer(*dispatch, dispatch->graphics_queue_family, slot.pool, slot.commands) != VK_SUCCESS ||
            dispatch->functions.CreateFence(dispatch->device, &FENCE, nullptr, &slot.done) != VK_SUCCESS)
            return E_OUTOFMEMORY;
         if (const HRESULT result = objects.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator)); FAILED(result))
            return result;
      }
      const HRESULT result = objects.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames.slots[0].allocator.Get(), nullptr, IID_PPV_ARGS(&list));
      return SUCCEEDED(result) ? list->Close() : result;
   }

   HRESULT CreateD3D12Swapchain(const VkSwapchainCreateInfoKHR& info, DXGI_FORMAT format)
   {
      parameters = GetPresentParameters(objects.factory.Get(), info.presentMode);
      DXGI_SWAP_CHAIN_DESC1 desc = GetSwapchainDesc(info, format, parameters);
      const bool waits = parameters.sync_interval != 0;
      if (waits)
         desc.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
      ComPtr<IDXGISwapChain1> created;
      if (const HRESULT result = objects.factory->CreateSwapChainForHwnd(objects.queue.Get(), window, &desc, nullptr, nullptr, &created); FAILED(result))
         return result;
      if (const HRESULT result = created.As(&swapchain); FAILED(result))
         return result;
      // Alt+Enter is the game's
      objects.factory->MakeWindowAssociation(window, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
      if (waits)
      {
         // As FIFO, which has one image on the display and the others behind it
         const UINT latency = std::max(uint32_t(frames.images.size()), 2u) - 1;
         if (const HRESULT result = swapchain->SetMaximumFrameLatency(latency); FAILED(result))
            return result;
         display_ready.Attach(swapchain->GetFrameLatencyWaitableObject());
         waits_due = 1;
      }
      return swapchain->SetColorSpace1(color_space);
   }

   // With VSync: until another present can be made. Once per present, as some games acquire several images before they present one.
   VkResult WaitForDisplay(uint64_t timeout_ns)
   {
      if (!display_ready.IsValid() || waits_due == 0)
         return VK_SUCCESS;
      const DWORD timeout_ms = DWORD(std::min(timeout_ns / 1'000'000, uint64_t(MAX_DISPLAY_WAIT_MS)));
      if (WaitForSingleObject(display_ready.Get(), timeout_ms) != WAIT_OBJECT_0)
      {
         if (timeout_ns / 1'000'000 < MAX_DISPLAY_WAIT_MS)
            return timeout_ns == 0 ? VK_NOT_READY : VK_TIMEOUT;
         if (!std::exchange(is_late_logged, true))
            Log::Warning("DXGI output: the display didn't take a frame in {} ms, the game goes on", MAX_DISPLAY_WAIT_MS);
      }
      waits_due--;
      return VK_SUCCESS;
   }

   // The game makes its next swapchain then, with another D3D12 device
   void Fail(const char* what, HRESULT result)
   {
      const HRESULT removed = objects.device->GetDeviceRemovedReason();
      Log::Error("DXGI output: {} (0x{:08X}, the device 0x{:08X})", what, uint32_t(result), uint32_t(removed));
      if (std::exchange(failed, true))
         return; // The first one is the cause
      failures++;
      failure = FAILED(removed) ? std::format("{}, its D3D12 device was lost", what) : what;
   }

   // Whether Vulkan is done with it
   bool IsFree(const Slot& slot, uint64_t timeout_ns) const { return !slot.is_submitted || Hooks::Vulkan::IsOver(dispatch->functions, dispatch->device, slot.done, timeout_ns); }

   // Whether they're gone: not while the GPU works with them
   bool Release(Frames& old, uint64_t timeout_ns)
   {
      if (!std::ranges::all_of(old.slots, [&](const Slot& slot) { return IsFree(slot, timeout_ns); }))
         return false;
      for (const Slot& slot : old.slots)
      {
         dispatch->functions.DestroyCommandPool(dispatch->device, slot.pool, nullptr);
         dispatch->functions.DestroyFence(dispatch->device, slot.done, nullptr);
      }
      old = {};
      return true;
   }

   // Both devices' work on the frames so far
   bool Drain()
   {
      if (!frames.drawn.fence || last_frame == 0)
         return true;
      const HRESULT drawn = Display::D3D12::WaitForFence(frames.drawn.fence.Get(), last_frame, fence_event.Get());
      // D3D12 would wait forever for a Vulkan device that is lost
      if (drawn == HRESULT_FROM_WIN32(WAIT_TIMEOUT))
         frames.drawn.fence->Signal(last_frame);
      const HRESULT copied = Display::D3D12::WaitForFence(frames.copied.fence.Get(), last_copied, fence_event.Get());
      // The presents come after the last copy, and DXGI's swapchain can't go before they ended
      ComPtr<ID3D12Fence> ended;
      if (FAILED(objects.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ended))) || FAILED(objects.queue->Signal(ended.Get(), 1)))
         return false;
      return SUCCEEDED(Display::D3D12::WaitForFence(ended.Get(), 1, fence_event.Get())) && SUCCEEDED(drawn) && SUCCEEDED(copied);
   }

   // ---- Present ----

   bool IsResized() const { return !AreEqual(GetClientSize(window), client_size); } // DXGI stretches the images and tells nothing

   bool WaitForCopy(const Slot& slot)
   {
      const HRESULT result = Display::D3D12::WaitForFence(frames.copied.fence.Get(), slot.copied, fence_event.Get());
      if (FAILED(result))
         Fail("a frame didn't end", result);
      return SUCCEEDED(result);
   }

   bool Record(const Slot& slot, const SharedImage& image)
   {
      const Hooks::Vulkan::DeviceFunctions& functions = dispatch->functions;
      constexpr VkCommandBufferBeginInfo BEGIN = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      if (functions.BeginCommandBuffer(slot.commands, &BEGIN) != VK_SUCCESS)
      {
         Fail("its commands couldn't be recorded", E_OUTOFMEMORY);
         return false;
      }
      // What composition draws next doesn't need what the image had, so it's never taken back
      Imports::GiveImages(functions, slot.commands, dispatch->graphics_queue_family, std::array{image.image.handle});
      return functions.EndCommandBuffer(slot.commands) == VK_SUCCESS;
   }

   // After the submission that signals `frame`
   HRESULT PresentInD3D12(Slot& slot, SharedImage& image, uint64_t frame)
   {
      ComPtr<ID3D12Resource> buffer;
      HRESULT result = slot.allocator->Reset();
      if (SUCCEEDED(result))
         result = list->Reset(slot.allocator.Get(), nullptr);
      if (SUCCEEDED(result))
         result = swapchain->GetBuffer(swapchain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer));
      if (FAILED(result))
         return result;
      std::array barriers = {MakeBarrier(image.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
         MakeBarrier(buffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST)};
      list->ResourceBarrier(UINT(barriers.size()), barriers.data());
      list->CopyResource(buffer.Get(), image.resource.Get());
      for (D3D12_RESOURCE_BARRIER& barrier : barriers)
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
      list->ResourceBarrier(UINT(barriers.size()), barriers.data());
      if (result = list->Close(); FAILED(result))
         return result;
      if (result = objects.queue->Wait(frames.drawn.fence.Get(), frame); FAILED(result))
         return result;
      ID3D12CommandList* const lists[] = {list.Get()};
      objects.queue->ExecuteCommandLists(1, lists);
      // Before the present, so that the image is free as soon as it's copied. Only what is signaled is waited for.
      if (result = objects.queue->Signal(frames.copied.fence.Get(), frame); FAILED(result))
         return result;
      last_copied = slot.copied = image.copied = frame;
      result = swapchain->Present(parameters.sync_interval, parameters.flags); // Also a success when nobody can see the window
      if (SUCCEEDED(result))
         waits_due++;
      return result;
   }

   const Capabilities capabilities = {.max_generated_frames = 0, .supports_scrgb = true};
   const DeviceDispatch* dispatch = nullptr; // It has the provider
   PFN_vkDeviceWaitIdle driver_wait_idle = nullptr;
   Hooks::Vulkan::AddedQueues acquire_family;
   VkQueue acquire_queue = VK_NULL_HANDLE;
   std::mutex acquire_mutex; // Of its calls. Innermost, but for the game's vkDeviceWaitIdle.
   std::vector<std::unique_ptr<std::byte>> handles; // The swapchains' so far: the game can destroy an old one once it has the next, so none is used twice
   bool has_swapchain = false;
   uint32_t failures = 0;
   std::string failure; // The last one, for the next swapchain
   bool is_late_logged = false;

   D3D12Objects objects; // Until a failure
   // Without one the waits poll, up to 16 ms late
   Microsoft::WRL::Wrappers::Event fence_event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
   std::vector<Frames> unfinished; // Of old swapchains, with Vulkan's work that didn't end in time

   // ---- The swapchain's ----
   HWND window = nullptr;
   VkExtent2D client_size = {}; // The window's then
   DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
   PresentParameters parameters;
   std::shared_ptr<Imports::Owner> owner;
   ComPtr<IDXGISwapChain3> swapchain;
   Imports::Handle display_ready; // With VSync alone
   uint32_t waits_due = 0; // For it: one before the first present, and one after each
   Frames frames;
   std::deque<uint32_t> free_images; // The one presented first is the first
   ComPtr<ID3D12GraphicsCommandList> list;
   uint64_t last_frame = 0;
   uint64_t last_copied = 0; // Of them, given to D3D12
   bool failed = false; // Until the game's next swapchain
   bool told_out_of_date = false; // By a present
};
} // namespace

std::unique_ptr<Provider> CreateDxgiOutput()
{
   return std::make_unique<DxgiOutput>();
}
} // namespace Luma::Effects::FG::Vulkan
