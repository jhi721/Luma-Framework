#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"

#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <framegeneration/include/vk/ffx_api_framegeneration_vk.h>

#include "Effects/FrameGeneration/Ffx.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Hooks/Vulkan/VulkanUpscalerFeatures.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/MonitorDisplay.hpp"
#include "System/Paths.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#endif

namespace Luma {
namespace Effects {
namespace FG {
namespace Vulkan {
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
namespace {
constexpr const wchar_t* FFX_DLL = L"amd_fidelityfx_framegeneration_vk.dll"; // Has AMD's loader's functions itself

// The library's limit
constexpr uint32_t MAX_IMAGES = 6;

// The library keeps the last device it was given in a global. Only compared.
std::atomic<VkDevice> active_device = VK_NULL_HANDLE;

// The game gets a handle that is the library's object, not a swapchain: nothing but the functions the library replaces can take it. Nor can the
// game wait on presents whose ids and fences it doesn't pass on.
constexpr std::array<std::string_view, 13> REFUSED_EXTENSIONS = {VK_KHR_PRESENT_ID_EXTENSION_NAME, "VK_KHR_present_id2", VK_KHR_PRESENT_WAIT_EXTENSION_NAME,
   "VK_KHR_present_wait2", VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME, "VK_KHR_swapchain_maintenance1", VK_KHR_SHARED_PRESENTABLE_IMAGE_EXTENSION_NAME,
   VK_EXT_DISPLAY_CONTROL_EXTENSION_NAME, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME, "VK_EXT_present_timing", VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME,
   VK_AMD_DISPLAY_NATIVE_HDR_EXTENSION_NAME, VK_NV_LOW_LATENCY_2_EXTENSION_NAME};

// ---- The library's own calls ----

// Version 4.0.2.4555 presents on a thread of its own, and tells that a present is done when its commands are submitted. Then its waits (for each
// change of its configuration too) use the queue during the present, which Vulkan forbids and can deadlock, and end before it. It also has the
// game's queue wait for what that thread has yet to submit, and then no binary semaphore the game signals there can be waited for. So five of its
// imports are Luma's, for this version alone: another may count or wait in another way. It has three more bugs: without an image to present (the
// window has a new size), its thread still signals the semaphore of image 0, which DropImageSignal takes out, ComposeFrame has the one that needs
// Luma's code, and it leaks a semaphore per image with each swapchain, which stays.
constexpr uint64_t KNOWN_VERSION = 0x0004'0000'0002'11CB; // 4.0.2.4555

struct PresentThread
{
   std::mutex queue_mutex; // The presenting queue's
   std::atomic<VkQueue> queue = VK_NULL_HANDLE;
   const DeviceDispatch* dispatch = nullptr; // Set before the library has its threads

   std::mutex mutex; // Of the rest
   std::condition_variable changed;
   uint32_t acquired = 0; // Images it has yet to present
   std::map<VkSemaphore, uint64_t> signaled; // The highest value of its timeline semaphores that a submission signals
};

PresentThread present_thread;

PFN_vkQueueSubmit library_queue_submit = nullptr;
PFN_vkQueueWaitIdle library_queue_wait_idle = nullptr;
PFN_vkQueuePresentKHR library_queue_present = nullptr;
PFN_vkAcquireNextImageKHR library_acquire_next_image = nullptr;
PFN_vkDeviceWaitIdle library_device_wait_idle = nullptr;

// Not for the others: what the game's waits for can still be submitted here
std::unique_lock<std::mutex> LockQueue(VkQueue queue)
{
   return queue == present_thread.queue ? std::unique_lock(present_thread.queue_mutex) : std::unique_lock<std::mutex>();
}

const VkTimelineSemaphoreSubmitInfo* FindTimeline(const VkSubmitInfo& submit)
{
   return Utils::Vulkan::FindInChain<VkTimelineSemaphoreSubmitInfo>(submit.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
}

// The values of binary semaphores are 0
bool AreWaitsSubmitted(std::span<const VkSubmitInfo> submits)
{
   for (const VkSubmitInfo& submit : submits)
   {
      const VkTimelineSemaphoreSubmitInfo* const timeline = FindTimeline(submit);
      for (uint32_t i = 0; timeline && i < std::min(submit.waitSemaphoreCount, timeline->waitSemaphoreValueCount); i++)
      {
         const auto found = present_thread.signaled.find(submit.pWaitSemaphores[i]);
         if (timeline->pWaitSemaphoreValues[i] > (found != present_thread.signaled.end() ? found->second : 0))
            return false;
      }
   }
   return true;
}

// Of a submission to the presenting queue without commands: the image's semaphore, the only binary one and the first. No present waits for it then,
// and one of before may still do. The timeline semaphores stay, the game's queue waits for them.
void DropImageSignal(VkSubmitInfo& submit, VkTimelineSemaphoreSubmitInfo& timeline)
{
   if (submit.commandBufferCount != 0 || std::min(submit.signalSemaphoreCount, timeline.signalSemaphoreValueCount) == 0 || timeline.pSignalSemaphoreValues[0] != 0)
      return;
   submit.signalSemaphoreCount--;
   submit.pSignalSemaphores++;
   timeline.signalSemaphoreValueCount--;
   timeline.pSignalSemaphoreValues++;
}

VkResult VKAPI_CALL LibraryQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
   if (queue != present_thread.queue)
   {
      std::unique_lock lock(present_thread.mutex);
      if (!present_thread.changed.wait_for(lock, std::chrono::seconds(2), [&] { return AreWaitsSubmitted({submits, count}); }))
         Log::Warning("FG FSR: a submission waits for one that never came");
   }
   VkSubmitInfo presenting;
   VkTimelineSemaphoreSubmitInfo presenting_timeline;
   if (const VkTimelineSemaphoreSubmitInfo* const timeline = queue == present_thread.queue && count == 1 ? FindTimeline(*submits) : nullptr)
   {
      presenting = *submits;
      presenting_timeline = *timeline;
      presenting.pNext = &presenting_timeline; // The library chains nothing else
      DropImageSignal(presenting, presenting_timeline);
      submits = &presenting;
   }
   VkResult result;
   {
      const std::unique_lock queue_lock = LockQueue(queue);
      const Hooks::Vulkan::QueueCall call(*present_thread.dispatch, queue); // The game's, from the library's threads too
      result = library_queue_submit(queue, count, submits, fence);
   }
   std::scoped_lock lock(present_thread.mutex);
   for (const VkSubmitInfo& submit : std::span(submits, result == VK_SUCCESS ? count : 0))
   {
      const VkTimelineSemaphoreSubmitInfo* const timeline = FindTimeline(submit);
      for (uint32_t i = 0; timeline && i < std::min(submit.signalSemaphoreCount, timeline->signalSemaphoreValueCount); i++)
      {
         if (const uint64_t value = timeline->pSignalSemaphoreValues[i])
            present_thread.signaled[submit.pSignalSemaphores[i]] = value;
      }
   }
   present_thread.changed.notify_all();
   return result;
}

VkResult VKAPI_CALL LibraryQueueWaitIdle(VkQueue queue)
{
   if (queue != present_thread.queue)
      return Hooks::Vulkan::WaitIdle(*present_thread.dispatch, queue);
   const std::unique_lock lock = LockQueue(queue);
   return library_queue_wait_idle(queue);
}

VkResult VKAPI_CALL LibraryAcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index)
{
   const VkResult result = library_acquire_next_image(device, swapchain, timeout, semaphore, fence, index);
   if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
   {
      std::scoped_lock lock(present_thread.mutex);
      present_thread.acquired++;
   }
   return result;
}

VkResult VKAPI_CALL LibraryQueuePresent(VkQueue queue, const VkPresentInfoKHR* present)
{
   std::unique_lock lock = LockQueue(queue);
   const VkResult result = library_queue_present(queue, present);
   lock = {};
   std::scoped_lock acquired_lock(present_thread.mutex);
   if (present_thread.acquired > 0)
      present_thread.acquired--;
   present_thread.changed.notify_all();
   return result;
}

// Only the end of its wait for its presents, after its four queues. The game's others may be in use.
VkResult VKAPI_CALL LibraryDeviceWaitIdle(VkDevice)
{
   std::unique_lock lock(present_thread.mutex);
   if (!present_thread.changed.wait_for(lock, std::chrono::seconds(2), [] { return present_thread.acquired == 0; }))
      Log::Warning("FG FSR: {} images were never presented", present_thread.acquired);
   lock.unlock();
   return LibraryQueueWaitIdle(present_thread.queue);
}

template <typename Function>
bool ReplaceImport(HMODULE module, const char* name, Function& original, std::type_identity_t<Function> replacement)
{
   auto* const base = reinterpret_cast<std::byte*>(module);
   const auto& headers = *reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
   auto* import = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + headers.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
   for (; import->Name; import++)
   {
      if (_stricmp(reinterpret_cast<const char*>(base + import->Name), "vulkan-1.dll") != 0)
         continue;
      const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + import->OriginalFirstThunk);
      auto* functions = reinterpret_cast<IMAGE_THUNK_DATA*>(base + import->FirstThunk);
      for (; names->u1.AddressOfData; names++, functions++)
      {
         if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) || std::strcmp(reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name, name) != 0)
            continue;
         DWORD protection = 0;
         if (!VirtualProtect(&functions->u1.Function, sizeof(functions->u1.Function), PAGE_READWRITE, &protection))
            return false;
         original = reinterpret_cast<Function>(functions->u1.Function);
         functions->u1.Function = reinterpret_cast<ULONG_PTR>(replacement);
         VirtualProtect(&functions->u1.Function, sizeof(functions->u1.Function), protection, &protection);
         return true;
      }
   }
   return false;
}

bool ReplaceImports(HMODULE library)
{
   return ReplaceImport(library, "vkQueueSubmit", library_queue_submit, &LibraryQueueSubmit) &&
      ReplaceImport(library, "vkQueueWaitIdle", library_queue_wait_idle, &LibraryQueueWaitIdle) &&
      ReplaceImport(library, "vkQueuePresentKHR", library_queue_present, &LibraryQueuePresent) &&
      ReplaceImport(library, "vkAcquireNextImageKHR", library_acquire_next_image, &LibraryAcquireNextImage) &&
      ReplaceImport(library, "vkDeviceWaitIdle", library_device_wait_idle, &LibraryDeviceWaitIdle);
}

// 16 bits a part, 0 when it has none. From its resources: a version.dll of another's can be in the process.
uint64_t GetFileVersion(HMODULE module)
{
   constexpr size_t FIXED_INFO = 40; // After the block's sizes and its name, "VS_VERSION_INFO"
   const HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(VS_VERSION_INFO), RT_VERSION);
   const HGLOBAL loaded = resource ? LoadResource(module, resource) : nullptr;
   if (!loaded || SizeofResource(module, resource) < FIXED_INFO + sizeof(VS_FIXEDFILEINFO))
      return 0;
   const auto& info = *reinterpret_cast<const VS_FIXEDFILEINFO*>(static_cast<const std::byte*>(LockResource(loaded)) + FIXED_INFO);
   return info.dwSignature == VS_FFI_SIGNATURE ? uint64_t(info.dwFileVersionMS) << 32 | info.dwFileVersionLS : 0;
}

// Never unloaded, as on D3D12. The error, empty when it's there.
std::string LoadApi(Ffx::Api& api)
{
   static std::mutex mutex;
   static Ffx::Api loaded;
   std::scoped_lock lock(mutex);
   if (!loaded.create)
   {
      Hooks::Scope::Guard scope;
      const std::filesystem::path path = System::Paths::GetRuntimeDirectory(L"FidelityFXFG", FFX_DLL) / FFX_DLL;
      if (const HMODULE existing = GetModuleHandleW(FFX_DLL); existing && System::Modules::GetPath(existing) != path)
         return "the game has its own";
      const HMODULE library = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
      if (!library)
         return "no amd_fidelityfx_framegeneration_vk.dll next to Luma";
      const uint64_t version = GetFileVersion(library);
      if (version != KNOWN_VERSION || !ReplaceImports(library) || !Ffx::FindFunctions(loaded, library))
      {
         FreeLibrary(library);
         if (version == KNOWN_VERSION)
            return "amd_fidelityfx_framegeneration_vk.dll doesn't have the functions Luma knows";
         return std::format("amd_fidelityfx_framegeneration_vk.dll is version {}.{}.{}.{}, Luma knows 4.0.2.4555 only", version >> 48, version >> 32 & 0xFFFF, version >> 16 & 0xFFFF, version & 0xFFFF);
      }
      Hooks::Scope::AddIgnoredModule(library);
   }
   api = loaded;
   return {};
}

FfxApiResource GetResource(const Image& image)
{
   const VkImageCreateInfo info = {.imageType = VK_IMAGE_TYPE_2D,
      .format = image.format,
      .extent = {image.extent.width, image.extent.height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .usage = image.usage};
   return ffxApiGetResourceVK(image.image, ffxApiGetImageResourceDescriptionVK(image.image, info, 0), FFX_API_RESOURCE_STATE_COMPUTE_READ);
}

VkImageLayout GetLayout(uint32_t state)
{
   switch (state)
   {
   case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS: return VK_IMAGE_LAYOUT_GENERAL;
   case FFX_API_RESOURCE_STATE_COPY_SRC: return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   case FFX_API_RESOURCE_STATE_PRESENT: return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
   default: return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   }
}

class FsrFgProvider final : public Provider
{
public:
   Type GetType() const override { return Type::FsrFg; }

   std::optional<LowLatencyType> GetLowLatency() const override { return std::nullopt; }

   const Capabilities& GetCapabilities() const override { return capabilities; }

   std::span<const std::string_view> GetRefusedExtensions() const override { return REFUSED_EXTENSIONS; }

   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch& instance) override
   {
      if (const std::string error = LoadApi(api); !error.empty())
         return std::unexpected(error);
      get_format_properties = instance.get_physical_device_format_properties;
      // It interpolates on the game's queue. The other three each have a thread or a wait of their own, and only the second one presents.
      using Hooks::Vulkan::UpscalerFeature;
      Hooks::Vulkan::DeviceAdditions additions = {
         .queues = {{.flags = VK_QUEUE_COMPUTE_BIT}, {.flags = VK_QUEUE_COMPUTE_BIT, .presents = true}, {}}, .sdks = Hooks::Vulkan::SDK_FSR};
      additions.features[size_t(UpscalerFeature::TimelineSemaphore)] = true;
      additions.features[size_t(UpscalerFeature::PartiallyBound)] = true;
      return additions;
   }

   void OnCreateDevice(const DeviceDispatch& dispatch_, std::span<const Hooks::Vulkan::AddedQueues> queues_) override
   {
      dispatch = &dispatch_;
      wait_idle = dispatch_.device_wait_idle;
      std::ranges::copy(queues_, queues.begin());
   }

   bool CanPresentFrom(VkQueue queue) override
   {
      if (queue == game_queue)
         return true;
      // The library submits to the queue it was made with, whichever presents. The game's next swapchain is for this one.
      game_queue = queue;
      Log::Info("FG FSR: the game presents from another queue, its swapchain is made again");
      return false;
   }

   std::expected<VkSwapchainKHR, std::string> CreateSwapchain(const VkSwapchainCreateInfoKHR& info, HWND window) override
   {
      if (!game_queue)
         game_queue = dispatch->graphics_queue;
      if (!game_queue)
         return std::unexpected("the game has no graphics queue yet");
      if (const std::string missing = FindMissing(info.imageFormat); !missing.empty())
         return std::unexpected("the device has no " + missing);
      // The driver's, which the library would take for its own (one of its own is retired first)
      if (info.oldSwapchain != VK_NULL_HANDLE)
         return std::unexpected("it can't replace the game's swapchain: restart the game");
      VkDevice expected = VK_NULL_HANDLE;
      if (!active_device.compare_exchange_strong(expected, dispatch->device))
         return std::unexpected("another Vulkan device uses it");
      if (!versions.analytical && !versions.ml)
      {
         VkDeviceContext device_context = GetDeviceContext(); // The library keeps it
         versions = Ffx::FindVersions(api, &device_context);
         if (!versions.analytical && !versions.ml)
         {
            active_device = VK_NULL_HANDLE;
            return std::unexpected("its library has no version for this card");
         }
      }

      const VkQueueInfoFFXAPI present_queue = GetQueue(1);
      present_thread.queue = present_queue.queue;
      present_thread.dispatch = dispatch;
      present_thread.acquired = 0;
      present_thread.signaled.clear();
      ffxCreateContextDescFrameGenerationSwapChainVersionVK version = {};
      version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_VK;
      version.version = FFX_FRAMEGENERATION_SWAPCHAIN_VK_VERSION;
      VkSwapchainKHR created = VK_NULL_HANDLE;
      // It uses the queue here, for each change of its configuration and in DestroySwapchain, while the game's other threads can submit
      Hooks::Vulkan::TakeTurns(*dispatch, game_queue);
      ffxCreateContextDescFrameGenerationSwapChainVK desc = {};
      desc.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK, &version.header};
      desc.physicalDevice = dispatch->physical_device;
      desc.device = dispatch->device;
      desc.swapchain = &created;
      desc.createInfo = info;
      // It refuses the structures it doesn't know (Reflex's), and Luma has no views of the images in another format
      desc.createInfo.pNext = nullptr;
      desc.createInfo.flags = 0;
      desc.createInfo.minImageCount = std::min(info.minImageCount, MAX_IMAGES);
      desc.gameQueue = {.queue = game_queue, .familyIndex = dispatch->graphics_queue_family};
      desc.asyncComputeQueue = GetQueue(0);
      desc.presentQueue = present_queue;
      desc.imageAcquireQueue = GetQueue(2);
      if (const ffxReturnCode_t result = api.create(&swapchain_context, &desc.header, nullptr); result != FFX_API_RETURN_OK || created == VK_NULL_HANDLE)
      {
         swapchain_context = nullptr;
         active_device = VK_NULL_HANDLE;
         Hooks::Vulkan::EndTurns(*dispatch);
         return std::unexpected(std::format("its swapchain wasn't made ({})", result));
      }
      functions = {};
      functions.header.type = FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK;
      api.query(&swapchain_context, &functions.header);
      swapchain = created;
      counted_presents = 0; // The library counts each swapchain's
      extent = info.imageExtent;
      format = info.imageFormat;
      hdr = info.imageColorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT;
      max_nits = System::Display::Query(window).peak_nits;
      // Without a configuration, which goes through a context, the swapchain presents with the library's own composition (ComposeFrame)
      if (!UpdateContext(context_version ? context_version : versions.analytical ? versions.analytical
                                                                                 : versions.ml,
             hdr ? context_flags | FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : context_flags & ~uint32_t(FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE),
             {extent.width, extent.height}))
      {
         DestroySwapchain();
         return std::unexpected("its context wasn't made");
      }
      return created;
   }

   void DestroySwapchain() override
   {
      TurnOff();
      DestroyGenerationContext();
      api.destroy(&swapchain_context, nullptr);
      swapchain_context = nullptr;
      functions.pOutDestroySwapchainFFXAPI(dispatch->device, swapchain, nullptr, reinterpret_cast<void*>(swapchain));
      swapchain = VK_NULL_HANDLE;
      for (Recording& recording : recordings)
      {
         dispatch->functions.DestroyCommandPool(dispatch->device, recording.pool, nullptr);
         dispatch->functions.DestroyFence(dispatch->device, recording.done, nullptr);
         recording = {};
      }
      active_device = VK_NULL_HANDLE;
      Hooks::Vulkan::EndTurns(*dispatch);
   }

   VkImageLayout GetPresentLayout() const override { return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; } // Its shaders read them

   VkResult GetImages(uint32_t* count, VkImage* images) override { return functions.pOutGetSwapchainImagesKHR(dispatch->device, swapchain, count, images); }

   VkResult Acquire(uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) override
   {
      return functions.pOutAcquireNextImageKHR(dispatch->device, swapchain, timeout, semaphore, fence, index);
   }

   VkResult Present(VkQueue queue, const VkPresentInfoKHR& present) override
   {
      VkPresentInfoKHR used = present;
      used.pNext = nullptr; // It doesn't take any
      return functions.pOutQueuePresentKHR(queue, &used);
   }

   void SetHdrMetadata(const VkHdrMetadataEXT& metadata) override { functions.pOutSetHdrMetadataEXT(dispatch->device, 1, &swapchain, &metadata); }

   VkResult WaitIdle() override
   {
      WaitForPresents();
      return Hooks::Vulkan::WaitIdle(*dispatch, wait_idle);
   }

   bool BeginFrame(const FrameRequest& frame) override
   {
      debug_view = frame.config.debug_view;
      const FrameConstants& constants = frame.inputs.constants;
      const uint64_t version = versions.Select(constants);
      const bool generates = frame.config.generate && version && constants.render_size.x > 1 && constants.render_size.y > 1 && UpdateContext(version, Ffx::GetContextFlags(constants, hdr), constants.render_size) &&
         Generate(frame);
      if (!generates)
         TurnOff(frame.frame_id);
      rendered_interval_ms = generates ? frame.config.GetRenderedIntervalMs() : 0.0;
      if (generates != std::exchange(generated, generates))
         counted_presents = 0;
      return generates;
   }

   PresentResult EndFrame(uint64_t) override
   {
      // Its thread presents after the game's call: the average of the last ones
      const uint64_t count = functions.pOutGetLastPresentCountFFXAPI(swapchain);
      present_counts[counted_presents++ % present_counts.size()] = count;
      PresentResult result;
      if (const size_t counted = std::min(counted_presents, present_counts.size()); generated && counted > 1)
      {
         const uint64_t first = present_counts[(counted_presents - counted) % present_counts.size()];
         result.frames = std::max(1u, uint32_t(std::lround(double(count - first) / double(counted - 1))));
      }
      result.generating = result.frames > 1;
      limiter.Wait(rendered_interval_ms);
      return result;
   }

   bool TurnOff() override
   {
      const bool turned_off = TurnOff(0);
      WaitForPresents();
      return turned_off;
   }

private:
   struct Recording
   {
      VkCommandPool pool = VK_NULL_HANDLE;
      VkCommandBuffer commands = VK_NULL_HANDLE;
      VkFence done = VK_NULL_HANDLE;
   };

   bool Check(const char* operation, ffxReturnCode_t result)
   {
      if (result == FFX_API_RETURN_OK)
         return true;
      if (std::exchange(last_error, result) != result)
         Log::Warning("FG FSR: {} failed ({})", operation, result);
      return false;
   }

   // And for its queues
   void WaitForPresents()
   {
      ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK wait = {};
      wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FGSWAPCHAIN_WAIT_FOR_PRESENTS_VK;
      Check("waiting for presents", api.dispatch(&swapchain_context, &wait.header));
   }

   VkDeviceContext GetDeviceContext() const { return {dispatch->device, dispatch->physical_device, dispatch->get_device_proc_addr}; }

   VkQueueInfoFFXAPI GetQueue(size_t index) const
   {
      const Hooks::Vulkan::AddedQueues& added = queues[index];
      VkQueue queue = VK_NULL_HANDLE;
      dispatch->get_device_queue(dispatch->device, added.family, added.first, &queue);
      Hooks::Vulkan::RecordDeviceQueue(dispatch->device, added.family, queue);
      return {.queue = queue, .familyIndex = added.family};
   }

   // The library doesn't check, it chooses its shaders by what the card has. Empty when nothing is missing.
   std::string FindMissing(VkFormat image_format) const
   {
      const Hooks::Vulkan::DeviceCreation& creation = dispatch->creation;
      if (!creation.HasStorageWithoutFormat())
         return "storage images without their format in the shader";
      if (!creation.shader_int16)
         return "shaderInt16";
      std::vector needed = {Hooks::Vulkan::UpscalerFeature::PartiallyBound, Hooks::Vulkan::UpscalerFeature::TimelineSemaphore};
      if (creation.Has(Hooks::Vulkan::UpscalerFeature::Float16))
         needed.push_back(Hooks::Vulkan::UpscalerFeature::Storage16);
      if (std::string missing = Hooks::Vulkan::FindMissingFeature(creation, Hooks::Vulkan::SDK_FSR, needed); !missing.empty())
         return missing;
      VkFormatProperties properties = {};
      get_format_properties(dispatch->physical_device, image_format, &properties);
      if (ffxApiGetSurfaceFormatVK(image_format) == FFX_API_SURFACE_FORMAT_UNKNOWN || !(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
         return std::format("storage images in the swapchain's format ({})", int(image_format));
      return {};
   }

   static ffxReturnCode_t DispatchGeneration(ffxDispatchDescFrameGeneration* desc, void* user_context)
   {
      auto& provider = *static_cast<FsrFgProvider*>(user_context);
      if (provider.hdr && desc->minMaxLuminance[1] <= 0.f)
         desc->minMaxLuminance[1] = provider.max_nits; // No HDR metadata was set
      return provider.api.dispatch(&provider.generation_context, &desc->header);
   }

   // What the library's own does without a UI image. That one keeps its pipelines in globals: for a second device it destroys them with the first,
   // which is gone, and never makes others.
   static ffxReturnCode_t ComposeFrame(ffxCallbackDescFrameGenerationPresent* desc, void* user_context)
   {
      const Hooks::Vulkan::DeviceFunctions& vk = static_cast<FsrFgProvider*>(user_context)->dispatch->functions;
      const auto commands = static_cast<VkCommandBuffer>(desc->commandList);
      constexpr VkAccessFlags ANY_ACCESS = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      const auto make_barrier = [](const FfxApiResource& resource, VkAccessFlags access, VkImageLayout layout) {
         return VkImageMemoryBarrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = ANY_ACCESS,
            .dstAccessMask = access,
            .oldLayout = GetLayout(resource.state),
            .newLayout = layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = reinterpret_cast<VkImage>(resource.resource),
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      };
      std::array barriers = {make_barrier(desc->currentBackBuffer, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
         make_barrier(desc->outputSwapChainBuffer, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)};
      vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
      const VkImageSubresourceLayers layers = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      const VkImageCopy region = {
         .srcSubresource = layers, .dstSubresource = layers, .extent = {desc->outputSwapChainBuffer.description.width, desc->outputSwapChainBuffer.description.height, 1}};
      vk.CmdCopyImage(commands, barriers[0].image, barriers[0].newLayout, barriers[1].image, barriers[1].newLayout, 1, &region);
      for (VkImageMemoryBarrier& barrier : barriers)
      {
         std::swap(barrier.oldLayout, barrier.newLayout);
         std::swap(barrier.srcAccessMask, barrier.dstAccessMask);
      }
      vk.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
      return FFX_API_RETURN_OK;
   }

   bool Configure(uint64_t frame_id, bool generate, const Image& hudless = {})
   {
      if (!generation_context)
         return !generate;
      ffxConfigureDescFrameGeneration config = {};
      config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
      config.swapChain = reinterpret_cast<void*>(swapchain);
      config.presentCallback = &ComposeFrame;
      config.presentCallbackUserContext = this;
      config.frameGenerationEnabled = generate;
      config.frameGenerationCallback = generate ? &DispatchGeneration : nullptr;
      config.frameGenerationCallbackUserContext = generate ? this : nullptr;
      config.onlyPresentGenerated = generate && debug_view == DebugView::GeneratedOnly;
      if (hudless)
         config.HUDLessColor = GetResource(hudless);
      config.generationRect = {0, 0, int32_t(extent.width), int32_t(extent.height)};
      config.frameID = frame_id;
      config.flags = Ffx::GetDebugFlags(debug_view) & ~uint32_t(FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES); // Drawn with the same kind of globals
      return Check("frame configuration", api.configure(&generation_context, &config.header));
   }

   bool TurnOff(uint64_t frame_id)
   {
      reset = true;
      return Configure(frame_id, false);
   }

   void DestroyGenerationContext()
   {
      if (generation_context)
         Check("destroying the generation context", api.destroy(&generation_context, nullptr));
      generation_context = nullptr;
   }

   bool UpdateContext(uint64_t version_id, uint32_t flags, Math::uint2 render_size)
   {
      if (generation_context && context_flags == flags && context_version == version_id && max_render_size.x >= render_size.x && max_render_size.y >= render_size.y)
         return true;
      if (generation_context)
      {
         TurnOff();
         DestroyGenerationContext();
      }
      ffxCreateBackendVKDesc backend = {};
      backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
      backend.deviceContext = GetDeviceContext();
      max_render_size = {std::max(extent.width, render_size.x), std::max(extent.height, render_size.y)};
      const Ffx::ContextRequest request = {
         .version = version_id,
         .flags = flags,
         .max_render_size = max_render_size,
         .display_size = {extent.width, extent.height},
         .format = ffxApiGetSurfaceFormatVK(format),
      };
      if (!Check("creating the generation context", Ffx::CreateContext(api, generation_context, backend.header, request)))
      {
         generation_context = nullptr;
         return false;
      }
      context_flags = flags;
      context_version = version_id;
      TurnOff(0);
      if (const char* const name = Ffx::FindVersionName(api, generation_context))
      {
         capabilities.version = name;
         Log::Info("FG FSR: {} runs", capabilities.version);
      }
      return true;
   }

   // The next recording, once the GPU is done with it. Null when it can't be: the GPU can be waiting for something the game does after its present.
   Recording* BeginRecording(uint64_t frame_id)
   {
      const Hooks::Vulkan::DeviceFunctions& vk = dispatch->functions;
      Recording& recording = recordings[frame_id % recordings.size()];
      if (!recording.pool)
      {
         // The fence stays for the next frame's try when only the rest can't be made
         const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
         if ((!recording.done && vk.CreateFence(dispatch->device, &fence_info, nullptr, &recording.done) != VK_SUCCESS) ||
            Hooks::Vulkan::CreateCommandBuffer(*dispatch, dispatch->graphics_queue_family, recording.pool, recording.commands) != VK_SUCCESS)
            return nullptr;
      }
      const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      if (vk.WaitForFences(dispatch->device, 1, &recording.done, VK_TRUE, 2'000'000'000) != VK_SUCCESS ||
         vk.ResetCommandPool(dispatch->device, recording.pool, 0) != VK_SUCCESS || vk.BeginCommandBuffer(recording.commands, &begin) != VK_SUCCESS)
         return nullptr;
      return &recording;
   }

   bool Generate(const FrameRequest& frame)
   {
      const Hooks::Vulkan::DeviceFunctions& vk = dispatch->functions;
      const FrameInputs& inputs = frame.inputs;
      const bool use_hudless = inputs.hudless && inputs.hudless.extent.width == extent.width && inputs.hudless.extent.height == extent.height && inputs.hudless.format == format;
      Recording* const recording = BeginRecording(frame.frame_id);
      if (!recording)
         return false;
      // After what wrote the inputs, in the queue's submissions before this one
      const VkMemoryBarrier barrier = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
      vk.CmdPipelineBarrier(recording->commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
      ffxDispatchDescFrameGenerationPrepareV2 prepare = Ffx::MakePrepare(inputs.constants, frame.frame_id, reset);
      prepare.commandList = recording->commands;
      prepare.depth = GetResource(inputs.depth);
      prepare.motionVectors = GetResource(inputs.motion_vectors);
      // Not the UI's own image: the library would draw it on both frames, and the game's has it already
      const bool prepared = Configure(frame.frame_id, true, use_hudless ? inputs.hudless : Image()) &&
         Check("preparing the frame", api.dispatch(&generation_context, &prepare.header));
      if (vk.EndCommandBuffer(recording->commands) != VK_SUCCESS || !prepared)
         return false;
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &recording->commands};
      vk.ResetFences(dispatch->device, 1, &recording->done);
      const auto submit_recording = [&] {
         const Hooks::Vulkan::QueueCall call(*dispatch, game_queue);
         return vk.QueueSubmit(game_queue, 1, &submit, recording->done);
      };
      if (submit_recording() != VK_SUCCESS)
      {
         // Its fence is never signaled
         vk.DestroyFence(dispatch->device, recording->done, nullptr);
         vk.DestroyCommandPool(dispatch->device, recording->pool, nullptr);
         *recording = {};
         return false;
      }
      reset = false;
      return true;
   }

   Ffx::Api api;
   Ffx::Versions versions;
   Capabilities capabilities = {.version = "FSR SDK 2.4.0"};
   uint32_t last_error = FFX_API_RETURN_OK;

   const DeviceDispatch* dispatch = nullptr; // It has the provider
   PFN_vkDeviceWaitIdle wait_idle = nullptr; // The driver's
   PFN_vkGetPhysicalDeviceFormatProperties get_format_properties = nullptr;
   std::array<Hooks::Vulkan::AddedQueues, 3> queues; // Compute, presenting, acquiring
   VkQueue game_queue = VK_NULL_HANDLE;

   ffxContext swapchain_context = nullptr;
   ffxQueryDescSwapchainReplacementFunctionsVK functions = {};
   VkSwapchainKHR swapchain = VK_NULL_HANDLE; // The library's object
   VkExtent2D extent = {};
   VkFormat format = VK_FORMAT_UNDEFINED;
   bool hdr = false;
   float max_nits = 0.f;

   ffxContext generation_context = nullptr;
   uint64_t context_version = 0;
   uint32_t context_flags = 0;
   Math::uint2 max_render_size = {};
   DebugView debug_view = DebugView::Off;
   bool reset = true;
   bool generated = false;
   std::array<Recording, 3> recordings;
   std::array<uint64_t, 9> present_counts = {}; // The library's, after each of the last presents
   size_t counted_presents = 0;
   LowLatency::FrameLimiter limiter;
   double rendered_interval_ms = 0.0; // The limiter's, from BeginFrame to EndFrame
};
} // namespace
#endif

std::unique_ptr<Provider> CreateFsrFg()
{
#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
   return std::make_unique<FsrFgProvider>();
#else
   return nullptr;
#endif
}
} // namespace Vulkan
} // namespace FG
} // namespace Effects
} // namespace Luma
