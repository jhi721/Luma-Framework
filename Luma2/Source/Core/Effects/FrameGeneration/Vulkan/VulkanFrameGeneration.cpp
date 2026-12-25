#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "Compatibility/CompatibilityModule.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "System/MonitorDisplay.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace Vulkan {
// The provider's own semaphore has the value once it has read a present's inputs (PresentResult). Null: the present's queue has.
struct InputsRead
{
   VkSemaphore semaphore = VK_NULL_HANDLE;
   uint64_t value = 0;
};

// What a present's provider may still read, until the fence of a submission after it and the provider's own semaphore
struct HeldInputs
{
   std::array<std::shared_ptr<const void>, 4> objects;
   VkFence fence = VK_NULL_HANDLE;
   InputsRead read;
};

struct DeviceState
{
   // The driver's, which the dispatch's go to for the other swapchains
   struct Functions
   {
      PFN_vkDestroySwapchainKHR destroy_swapchain = nullptr;
      PFN_vkGetSwapchainImagesKHR get_swapchain_images = nullptr;
      PFN_vkQueuePresentKHR queue_present = nullptr;
      PFN_vkAcquireNextImageKHR acquire_next_image = nullptr;
      PFN_vkAcquireNextImage2KHR acquire_next_image2 = nullptr;
      PFN_vkDeviceWaitIdle device_wait_idle = nullptr;
      PFN_vkSetHdrMetadataEXT set_hdr_metadata = nullptr;
   };

   struct Retired
   {
      VkSwapchainKHR swapchain = VK_NULL_HANDLE;
      std::shared_ptr<const void> game_images;
   };

   enum class Owner : uint8_t
   {
      Driver,
      Provider,
      Retired, // Nobody's: the game has yet to destroy it
   };

   Functions driver;
   std::unique_ptr<Provider> provider;

   std::mutex mutex; // Of the five
   VkSwapchainKHR swapchain = VK_NULL_HANDLE; // The provider's
   bool is_creating = false; // It, on another thread
   uint32_t other_presents = 0; // In a row, without it
   std::vector<Retired> retired;
   std::map<VkSwapchainKHR, std::vector<VkSemaphore>> split_waits; // By image, of the swapchains presented with others (SplitWaits)

   std::mutex read_mutex; // Of `last_read`, through the wait for it too: the semaphore lives that long
   InputsRead last_read; // The last of `held`

   // ---- Of the thread that presents the provider's swapchain ----
   HWND window = nullptr;
   VkExtent2D extent = {};
   FrameInputs pending;
   bool is_queue_refused = false; // The game presents from a queue without graphics
   std::vector<HeldInputs> held; // Oldest first
   std::vector<VkFence> fences; // Free ones
   uint64_t frame_id = 0;
   uint32_t refresh_rate = 0;
   uint32_t refresh_rate_age = 0; // Presents until it's asked again
   RuntimeInfo info;

   Owner GetOwner(VkSwapchainKHR handle)
   {
      std::scoped_lock lock(mutex);
      // A new swapchain can have a retired one's handle
      if (handle != VK_NULL_HANDLE && handle == swapchain)
         return Owner::Provider;
      return std::ranges::contains(retired, handle, &Retired::swapchain) ? Owner::Retired : Owner::Driver;
   }
};

namespace {
using Owner = DeviceState::Owner;

std::mutex unavailable_mutex;
std::string unavailable_reason; // Of the last device or swapchain without a provider

void SetUnavailable(std::string reason)
{
   std::scoped_lock lock(unavailable_mutex);
   if (reason != unavailable_reason)
      Log::Info("FG: {}", reason);
   unavailable_reason = std::move(reason);
}

void ClearUnavailable()
{
   std::scoped_lock lock(unavailable_mutex);
   unavailable_reason.clear();
}

std::unique_ptr<Provider> CreateProvider(Type type)
{
#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE
   return type == Type::DlssG || type == Type::FsrFg ? CreateBridge(type) : nullptr;
#else
   switch (type)
   {
   case Type::DlssG: return CreateDlssG();
   case Type::FsrFg: return CreateFsrFg();
   case Type::XeSSFG: return CreateXeSSFG();
   case Type::Count: break;
   }
   return nullptr;
#endif
}

// ---- Present ----

// Tagged by the presented frame's commands, and Luma's: a game image tagged by reference has the layout of its own command buffer
Image FindWritten(VkDevice device, uint64_t name)
{
   Image found = Resources::Database::Vulkan::FindSubmitted(device, name);
   return found.object ? found : Image();
}

// The display's now: the window can move to another, and the mode can change
uint32_t GetRefreshRate(DeviceState& state)
{
   constexpr uint32_t CHECK_INTERVAL = 120;
   if (state.refresh_rate_age-- == 0)
   {
      state.refresh_rate_age = CHECK_INTERVAL;
      state.refresh_rate = System::Display::GetRefreshRate(state.window);
   }
   return state.refresh_rate;
}

VkResult WaitUntilRead(const DeviceDispatch& dispatch, const InputsRead& read, uint64_t timeout_ns)
{
   const VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &read.semaphore, .pValues = &read.value};
   return read.semaphore ? dispatch.functions.WaitSemaphores(dispatch.device, &wait, timeout_ns) : VK_SUCCESS;
}

// For all of them together. Those that aren't done by then stay for a later ReleaseHeld.
VkResult WaitForHeld(const DeviceDispatch& dispatch, const DeviceState& state, uint64_t timeout_ns)
{
   const auto start = std::chrono::steady_clock::now();
   const auto get_left = [&] { return timeout_ns - std::min(timeout_ns, uint64_t((std::chrono::steady_clock::now() - start) / std::chrono::nanoseconds(1))); };
   for (const HeldInputs& held : state.held)
   {
      VkResult result = dispatch.functions.WaitForFences(dispatch.device, 1, &held.fence, VK_TRUE, get_left());
      if (result == VK_SUCCESS)
         result = WaitUntilRead(dispatch, held.read, get_left());
      if (result != VK_SUCCESS)
         return result;
   }
   return VK_SUCCESS;
}

void ReleaseHeld(const DeviceDispatch& dispatch, DeviceState& state, bool all)
{
   const auto is_done = [&](const HeldInputs& held) {
      uint64_t value = 0;
      return dispatch.functions.GetFenceStatus(dispatch.device, held.fence) == VK_SUCCESS &&
         (!held.read.semaphore || (dispatch.functions.GetSemaphoreCounterValue(dispatch.device, held.read.semaphore, &value) == VK_SUCCESS && value >= held.read.value));
   };
   const auto end = all ? state.held.end() : std::ranges::find_if_not(state.held, is_done);
   for (auto held = state.held.begin(); held != end; ++held)
      state.fences.push_back(held->fence);
   state.held.erase(state.held.begin(), end);
   if (state.held.empty())
   {
      std::scoped_lock lock(state.read_mutex);
      state.last_read = {};
   }
}

// Only their lifetime. The queue's later work can write them: FSR reads them on the queue before it, and DLSS-G blocks the queue until it has.
void HoldInputs(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue, const PresentResult& result)
{
   HeldInputs held = {.objects = {state.pending.depth.object, state.pending.motion_vectors.object, state.pending.hudless.object, state.pending.ui.object},
      .read = {result.inputs_ready, result.inputs_value}};
   if (std::ranges::none_of(held.objects, [](const auto& object) { return object != nullptr; }))
      return;
   if (!state.fences.empty())
   {
      held.fence = state.fences.back();
      state.fences.pop_back();
      dispatch.functions.ResetFences(dispatch.device, 1, &held.fence);
   }
   else
   {
      const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      if (dispatch.functions.CreateFence(dispatch.device, &fence_info, nullptr, &held.fence) != VK_SUCCESS)
         return;
   }
   const auto submit = [&] {
      const Hooks::Vulkan::QueueCall call(dispatch, queue);
      return dispatch.functions.QueueSubmit(queue, 0, nullptr, held.fence);
   };
   if (const VkResult submitted = submit(); submitted != VK_SUCCESS)
   {
      Log::Error("FG: the submission after the present failed ({})", int32_t(submitted));
      dispatch.functions.DestroyFence(dispatch.device, held.fence, nullptr);
      return;
   }
   std::unique_lock lock(state.read_mutex);
   state.last_read = held.read;
   lock.unlock();
   state.held.push_back(std::move(held));
}

void BeginPresent(DeviceState& state)
{
   Provider& provider = *state.provider;
   const FrameInputs& inputs = state.pending;
   const bool has_inputs = inputs.depth && inputs.motion_vectors;
   const bool enabled = ShouldGenerate() && MatchesSelection(provider.GetType(), GetProvider());
   const bool requested = enabled && has_inputs;
   // The provider owns the swapchain's latency, so its mode follows the setting with generation off too
   const LowLatencyMode mode = requested ? std::max(LowLatency::GetMode(), LowLatencyMode::On) : LowLatency::GetMode();
   // A menu's frame can have no captured inputs. Never recycle its present's ID. FSR starts over when it doesn't count up by one.
   state.frame_id = provider.GetType() == Type::FsrFg ? state.frame_id + 1 : std::max(state.frame_id + 1, inputs.constants.frame_index + 1);
   const Config config = {.generate = requested,
      .generated_frames = ClampGeneratedFrames(GetRequestedGeneratedFrames(), provider.GetCapabilities()),
      .fps_limit = GetFpsLimit(GetRefreshRate(state)),
      .debug_view = GetDebugView(provider.GetType())};
   const bool generate = provider.BeginFrame({
      .config = config,
      .inputs = inputs,
      .frame_id = state.frame_id,
      .low_latency = mode,
      .idle_reason = !enabled ? "frame generation is off" : !has_inputs ? "no depth or motion vectors captured"
                                                                        : nullptr,
   });

   RuntimeInfo& info = state.info;
   const uint64_t frames_captured = info.frames_captured + has_inputs;
   info = GetBaseRuntimeInfo();
   info.active_provider = provider.GetType();
   info.active_low_latency = provider.GetLowLatency();
   info.capabilities = provider.GetCapabilities();
   info.generating = generate;
   if (!generate)
      info.unavailable_reason = provider.GetIdleReason();
   info.requested_multiplier = config.generated_frames + 1;
   info.fps_limit = generate ? config.fps_limit : 0.f;
   info.has_depth = bool(inputs.depth);
   info.has_motion_vectors = bool(inputs.motion_vectors);
   info.has_hudless = bool(inputs.hudless);
   info.has_ui = bool(inputs.ui);
   info.frames_captured = frames_captured;
}

void EndPresent(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue)
{
   const PresentResult result = state.provider->EndFrame(state.frame_id);
   state.info.presented_frames = result.frames;
   state.info.generating = state.info.generating && result.generating;
   state.info.sdk_presented_frames = result.sdk_frames;
   state.info.sdk_status = result.sdk_status;
   HoldInputs(dispatch, state, queue, result);
   state.pending = {};
   PublishRuntimeInfo(state.info);
}

// A present waits for its semaphores even when it shows nothing
VkResult SubmitWaits(const DeviceDispatch& dispatch, VkQueue queue, const VkPresentInfoKHR& present, std::span<const VkSemaphore> signals = {})
{
   if (present.waitSemaphoreCount == 0)
      return VK_SUCCESS;
   const std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
   const VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = present.waitSemaphoreCount, .pWaitSemaphores = present.pWaitSemaphores, .pWaitDstStageMask = stages.data(), .signalSemaphoreCount = uint32_t(signals.size()), .pSignalSemaphores = signals.data()};
   const Hooks::Vulkan::QueueCall call(dispatch, queue);
   return dispatch.functions.QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
}

// A semaphore for each of the present's swapchains, signaled after all it waits for. None when it waits for none. The CPU doesn't wait: the game
// may have to submit first what the queue is waiting for.
VkResult SplitWaits(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue, const VkPresentInfoKHR& present, std::vector<VkSemaphore>& semaphores)
{
   for (uint32_t i = 0; i < present.swapchainCount && present.waitSemaphoreCount != 0; i++)
   {
      std::scoped_lock lock(state.mutex);
      // The image's last present is done with it: the game has acquired the image since
      std::vector<VkSemaphore>& of_images = state.split_waits[present.pSwapchains[i]];
      const uint32_t image = present.pImageIndices[i];
      if (of_images.size() <= image)
         of_images.resize(image + 1, VK_NULL_HANDLE);
      const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      if (of_images[image] == VK_NULL_HANDLE)
      {
         if (const VkResult result = dispatch.functions.CreateSemaphore(dispatch.device, &info, nullptr, &of_images[image]); result != VK_SUCCESS)
            return result;
      }
      semaphores.push_back(of_images[image]);
   }
   return SubmitWaits(dispatch, queue, present, semaphores);
}

void DestroySplitWaits(const DeviceDispatch& dispatch, DeviceState& state, VkSwapchainKHR swapchain)
{
   std::scoped_lock lock(state.mutex);
   for (const VkSemaphore semaphore : state.split_waits[swapchain])
      dispatch.functions.DestroySemaphore(dispatch.device, semaphore, nullptr);
   state.split_waits.erase(swapchain);
}

bool IsGraphicsQueueShared(const DeviceDispatch& dispatch)
{
   return dispatch.graphics_queue_use && dispatch.graphics_queue_use->shared.load();
}

// The providers take the graphics queue's images and inputs, and none of their guides has another queue present. Once Luma shares the graphics queue
// with a window that is presented like that, there is none for the others either: a provider's calls and waits on the queue can't take turns.
bool CanPresentFrom(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue)
{
   if (Hooks::Vulkan::FindQueueFamily(queue) == dispatch.graphics_queue_family && !IsGraphicsQueueShared(dispatch))
      return state.provider->CanPresentFrom(queue);
   state.is_queue_refused = true; // The game's next swapchain has no provider
   return false;
}

// Another window's: the provider's swapchain can be made or destroyed meanwhile
VkResult PresentToDriver(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue, const VkPresentInfoKHR& present)
{
   const Hooks::Vulkan::QueueCall call(dispatch, queue);
   return state.driver.queue_present(queue, &present);
}

VkResult PresentOne(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue, const VkPresentInfoKHR& present)
{
   const VkSwapchainKHR swapchain = present.pSwapchains[0];
   const Owner owner = state.GetOwner(swapchain);
   if (owner == Owner::Retired || (owner == Owner::Provider && !CanPresentFrom(dispatch, state, queue)))
   {
      const VkResult submitted = SubmitWaits(dispatch, queue, present);
      return submitted == VK_SUCCESS ? VK_ERROR_OUT_OF_DATE_KHR : submitted;
   }
   if (owner == Owner::Driver)
      return PresentToDriver(dispatch, state, queue, present);
   ReleaseHeld(dispatch, state, false);
   BeginPresent(state);
   const VkResult result = state.provider->Present(queue, present);
   if (result != VK_ERROR_DEVICE_LOST)
      EndPresent(dispatch, state, queue);
   return result;
}

// ---- The dispatch's functions, inside a scope: the providers call the loader ----

DeviceState& GetState(const DeviceDispatch& dispatch)
{
   return *dispatch.frame_generation;
}

// DLSS-G blocks the queue with a signal that it submits up to a frame later, and what a driver's present waits for can't come after that
// (VUID-vkQueuePresentKHR-pWaitSemaphores-03268), whichever thread and queue it's on. Not while Luma keeps a shared queue to this thread: DLSS-G
// presents nothing then.
void WaitBeforeDriverPresent(const DeviceDispatch& dispatch, DeviceState& state)
{
   if (IsGraphicsQueueShared(dispatch))
      return;
   std::scoped_lock lock(state.read_mutex);
   WaitUntilRead(dispatch, state.last_read, UINT64_MAX);
}

VkResult VKAPI_CALL QueuePresent(VkQueue queue, const VkPresentInfoKHR* present)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(queue);
   DeviceState& state = GetState(*dispatch);
   const std::span<const VkSwapchainKHR> swapchains = {present->pSwapchains, present->swapchainCount};
   if (std::ranges::all_of(swapchains, [&](VkSwapchainKHR swapchain) { return state.GetOwner(swapchain) == Owner::Driver; }))
   {
      WaitBeforeDriverPresent(*dispatch, state);
      return PresentToDriver(*dispatch, state, queue, *present);
   }
   VkPresentInfoKHR one = *present;
   std::vector<VkSemaphore> semaphores;
   if (swapchains.size() > 1)
   {
      WaitBeforeDriverPresent(*dispatch, state);
      // The provider's is presented alone, without what the game chained for all of them
      if (const VkResult result = SplitWaits(*dispatch, state, queue, *present, semaphores); result != VK_SUCCESS)
         return result;
      one.pNext = nullptr;
      one.waitSemaphoreCount = semaphores.empty() ? 0 : 1;
      one.swapchainCount = 1;
   }
   VkResult worst = VK_SUCCESS;
   // The provider's last: DLSS-G blocks the queue after it until its frames are made
   for (const bool is_provider : {false, true})
   {
      for (size_t i = 0; i < swapchains.size(); i++)
      {
         if ((state.GetOwner(swapchains[i]) == Owner::Provider) != is_provider)
            continue;
         if (!semaphores.empty())
            one.pWaitSemaphores = &semaphores[i];
         one.pSwapchains = &present->pSwapchains[i];
         one.pImageIndices = &present->pImageIndices[i];
         one.pResults = present->pResults ? &present->pResults[i] : nullptr;
         const VkResult result = PresentOne(*dispatch, state, queue, one);
         if (one.pResults)
            *one.pResults = result;
         if (result < VK_SUCCESS || worst == VK_SUCCESS)
            worst = result;
      }
   }
   return worst;
}

VkResult VKAPI_CALL GetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images)
{
   Hooks::Scope::Guard scope;
   DeviceState& state = GetState(*Hooks::Vulkan::FindDevice(device));
   switch (state.GetOwner(swapchain))
   {
   case Owner::Provider: return state.provider->GetImages(count, images);
   case Owner::Retired: *count = 0; return VK_SUCCESS;
   default: return state.driver.get_swapchain_images(device, swapchain, count, images);
   }
}

VkResult VKAPI_CALL AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index)
{
   Hooks::Scope::Guard scope;
   DeviceState& state = GetState(*Hooks::Vulkan::FindDevice(device));
   switch (state.GetOwner(swapchain))
   {
   case Owner::Provider: return state.provider->Acquire(timeout, semaphore, fence, index);
   case Owner::Retired: return VK_ERROR_OUT_OF_DATE_KHR;
   default: return state.driver.acquire_next_image(device, swapchain, timeout, semaphore, fence, index);
   }
}

VkResult VKAPI_CALL AcquireNextImage2(VkDevice device, const VkAcquireNextImageInfoKHR* info, uint32_t* index)
{
   Hooks::Scope::Guard scope;
   DeviceState& state = GetState(*Hooks::Vulkan::FindDevice(device));
   switch (state.GetOwner(info->swapchain))
   {
   case Owner::Provider: return state.provider->Acquire(info->timeout, info->semaphore, info->fence, index);
   case Owner::Retired: return VK_ERROR_OUT_OF_DATE_KHR;
   default: return state.driver.acquire_next_image2(device, info, index);
   }
}

bool HasSwapchain(DeviceState& state)
{
   std::scoped_lock lock(state.mutex);
   return state.swapchain != VK_NULL_HANDLE;
}

VkResult VKAPI_CALL DeviceWaitIdle(VkDevice device)
{
   Hooks::Scope::Guard scope;
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   DeviceState& state = GetState(*dispatch);
   return HasSwapchain(state) ? state.provider->WaitIdle() : Hooks::Vulkan::WaitIdle(*dispatch, state.driver.device_wait_idle);
}

void VKAPI_CALL SetHdrMetadata(VkDevice device, uint32_t count, const VkSwapchainKHR* swapchains, const VkHdrMetadataEXT* metadata)
{
   DeviceState& state = GetState(*Hooks::Vulkan::FindDevice(device));
   for (uint32_t i = 0; i < count; i++)
   {
      const Owner owner = state.GetOwner(swapchains[i]);
      if (owner == Owner::Provider)
         state.provider->SetHdrMetadata(metadata[i]);
      else if (owner == Owner::Driver)
         state.driver.set_hdr_metadata(device, 1, &swapchains[i], &metadata[i]);
   }
}

void VKAPI_CALL DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   DeviceState& state = GetState(*dispatch);
   if (state.GetOwner(swapchain) == Owner::Provider)
   {
      state.provider->DestroySwapchain();
      // It waited for its own work, and its semaphores are gone
      for (HeldInputs& held : state.held)
         held.read = {};
      std::unique_lock read_lock(state.read_mutex);
      state.last_read = {};
      read_lock.unlock();
      ReleaseHeld(*dispatch, state, false);
      std::scoped_lock lock(state.mutex);
      state.swapchain = VK_NULL_HANDLE;
   }
   else
      state.driver.destroy_swapchain(device, swapchain, allocator);
   DestroySplitWaits(*dispatch, state, swapchain);
}
} // namespace

DevicePlan::DevicePlan() = default;
DevicePlan::DevicePlan(DevicePlan&&) noexcept = default;
DevicePlan& DevicePlan::operator=(DevicePlan&&) noexcept = default;
DevicePlan::~DevicePlan() = default;

std::optional<AdaptedApplication> AdaptApplication(const VkApplicationInfo& application)
{
   constexpr uint32_t VENDOR_NVIDIA = 0x10DE;
   const std::vector<Type> candidates = IsSelected() ? GetCandidates(GetProvider(), VENDOR_NVIDIA) : std::vector<Type>();
   if (candidates.empty() || candidates.front() != Type::DlssG || !application.pEngineName || std::string_view(application.pEngineName) != "DXVK")
      return std::nullopt;
   const bool asks_for_nvidia = GetProvider() == FG::Provider::DlssG;
   const std::optional<VkApplicationInfo> info = AdaptDxvk(application, asks_for_nvidia);
   return info ? std::optional(AdaptedApplication{.info = *info, .asked_for_nvidia = asks_for_nvidia}) : std::nullopt;
}

void RestoreEnvironment()
{
   RestoreDxvk();
}

std::vector<std::string_view> GetHiddenExtensions(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance)
{
   std::vector<std::string_view> extensions;
   if (!IsSelected() || Hooks::Vulkan::IsLayer() || !instance.get_physical_device_properties)
      return extensions;
   VkPhysicalDeviceProperties properties = {};
   instance.get_physical_device_properties(physical_device, &properties);
   for (const Type type : GetCandidates(GetProvider(), properties.vendorID))
   {
      if (const std::unique_ptr<Provider> provider = CreateProvider(type))
         extensions.append_range(provider->GetRefusedExtensions(instance));
   }
   return extensions;
}

std::vector<DevicePlan> PlanDevice(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance, const VkDeviceCreateInfo& game)
{
   std::vector<DevicePlan> plans;
   const std::span<const char* const> extensions = {game.ppEnabledExtensionNames, game.enabledExtensionCount};
   if (!IsSelected() || !instance || !instance->get_physical_device_properties ||
      std::ranges::none_of(extensions, [](std::string_view name) { return name == VK_KHR_SWAPCHAIN_EXTENSION_NAME; }))
      return plans;
   if (Hooks::Vulkan::IsLayer())
   {
      SetUnavailable("It isn't available with Luma as a Vulkan layer");
      return plans;
   }
   Hooks::Vulkan::WatchProviderCalls();
   VkPhysicalDeviceProperties properties = {};
   instance->get_physical_device_properties(physical_device, &properties);
   for (const Type type : GetCandidates(GetProvider(), properties.vendorID))
   {
      DevicePlan plan;
      plan.provider = CreateProvider(type);
      if (!plan.provider)
         continue;
      if (const auto refused = std::ranges::find_first_of(extensions, plan.provider->GetRefusedExtensions(*instance), std::ranges::equal_to{}, [](const char* name) { return std::string_view(name); });
         refused != extensions.end())
      {
         ReportUnavailable(*plan.provider, std::format("the game uses {}", *refused));
         continue;
      }
      std::expected<Hooks::Vulkan::DeviceAdditions, std::string> additions = plan.provider->Prepare(physical_device, *instance);
      if (!additions)
      {
         ReportUnavailable(*plan.provider, additions.error());
         continue;
      }
      plan.additions = std::move(*additions);
      plans.push_back(std::move(plan));
   }
   Compatibility::WatchVulkanNgx();
   return plans;
}

std::string FindObstacle(Provider& provider, VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance)
{
   return provider.FindObstacle(physical_device, instance);
}

void ReportUnavailable(const Provider& provider, std::string_view reason)
{
   SetUnavailable(std::format("{} isn't available, {}", GetTypeName(provider.GetType()), reason));
}

void OnCreateDevice(VkDevice device, DevicePlan plan, std::span<const Hooks::Vulkan::AddedQueues> queues)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !plan.provider || !dispatch->create_swapchain || !dispatch->functions.QueueWaitIdle)
      return;
   if (!dispatch->graphics_queue_use)
      dispatch->graphics_queue_use = std::make_shared<Hooks::Vulkan::GraphicsQueueUse>(); // Before the game has its queues
   plan.provider->OnCreateDevice(*dispatch, queues);
   Log::Info("FG: the device was made for {}", GetTypeName(plan.provider->GetType()));
   auto state = std::make_shared<DeviceState>();
   state->provider = std::move(plan.provider);
   state->driver = {
      .destroy_swapchain = std::exchange(dispatch->destroy_swapchain, &DestroySwapchain),
      .get_swapchain_images = std::exchange(dispatch->get_swapchain_images, &GetSwapchainImages),
      .queue_present = std::exchange(dispatch->queue_present, &QueuePresent),
      .acquire_next_image = std::exchange(dispatch->acquire_next_image, &AcquireNextImage),
      .acquire_next_image2 = dispatch->acquire_next_image2,
      .device_wait_idle = std::exchange(dispatch->device_wait_idle, &DeviceWaitIdle),
      .set_hdr_metadata = dispatch->functions.SetHdrMetadataEXT,
   };
   if (dispatch->acquire_next_image2)
      dispatch->acquire_next_image2 = &AcquireNextImage2;
   if (dispatch->functions.SetHdrMetadataEXT)
      dispatch->functions.SetHdrMetadataEXT = &SetHdrMetadata;
   dispatch->frame_generation = std::move(state);
   ClearUnavailable();
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (!dispatch.frame_generation)
      return;
   DeviceState& state = GetState(dispatch);
   // The game may have left it
   if (state.swapchain != VK_NULL_HANDLE)
      DestroySwapchain(dispatch.device, state.swapchain, nullptr);
   state.retired.clear();
   while (!state.split_waits.empty())
      DestroySplitWaits(dispatch, state, state.split_waits.begin()->first);
   WaitForHeld(dispatch, state, UINT64_MAX); // The game's own work is over
   ReleaseHeld(dispatch, state, true);
   for (const VkFence fence : state.fences)
      dispatch.functions.DestroyFence(dispatch.device, fence, nullptr);
   state.fences.clear();
   state.provider.reset();
   PublishRuntimeInfo(GetBaseRuntimeInfo());
}

VkSwapchainKHR CreateSwapchain(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& info, HWND window)
{
   if (!dispatch.frame_generation || Compatibility::HasNativeFg())
      return VK_NULL_HANDLE;
   // With the setting off too, for when it's turned on again: only the game can replace a swapchain, and not every SDK can take the driver's place
   DeviceState& state = GetState(dispatch);
   std::unique_lock lock(state.mutex);
   if (state.swapchain != VK_NULL_HANDLE || state.is_creating)
      return VK_NULL_HANDLE; // Another window's
   state.is_creating = true;
   lock.unlock();
   Hooks::Scope::Guard scope;
   std::expected<VkSwapchainKHR, std::string> swapchain;
   if (state.is_queue_refused)
      swapchain = std::unexpected("the game presents from a queue without graphics");
   else if (info.imageFormat == VK_FORMAT_R16G16B16A16_SFLOAT)
      swapchain = std::unexpected("it can't present scRGB");
   else
      swapchain = state.provider->CreateSwapchain(info, window);
   lock.lock();
   state.is_creating = false;
   if (!swapchain)
   {
      lock.unlock();
      ReportUnavailable(*state.provider, swapchain.error());
      return VK_NULL_HANDLE;
   }
   state.swapchain = *swapchain;
   state.other_presents = 0;
   state.window = window;
   state.extent = info.imageExtent;
   state.refresh_rate_age = 0;
   lock.unlock();
   ClearUnavailable();
   const Capabilities& capabilities = state.provider->GetCapabilities();
   Log::Info("FG: {} started ({}, up to {}x)", GetTypeName(state.provider->GetType()), capabilities.version, capabilities.max_generated_frames + 1);
   return *swapchain;
}

bool OwnsSwapchain(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   return dispatch.frame_generation && GetState(dispatch).GetOwner(swapchain) == Owner::Provider;
}

VkImageLayout GetPresentLayout(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   return OwnsSwapchain(dispatch, swapchain) ? GetState(dispatch).provider->GetPresentLayout() : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
}

void Suspend(const DeviceDispatch& dispatch)
{
   if (!dispatch.frame_generation || !HasSwapchain(GetState(dispatch)))
      return;
   DeviceState& state = GetState(dispatch);
   Hooks::Scope::Guard scope;
   if (!state.provider->TurnOff())
      Log::Warning("FG: {} couldn't be turned off", GetTypeName(state.provider->GetType()));
   // Not vkDeviceWaitIdle: the game's other threads can be using its queues
   const VkResult result = WaitForHeld(dispatch, state, 2'000'000'000);
   if (result != VK_SUCCESS)
      Log::Warning("FG: the wait for {}'s work failed ({})", GetTypeName(state.provider->GetType()), int32_t(result));
   ReleaseHeld(dispatch, state, result == VK_ERROR_DEVICE_LOST);
   state.pending = {};
}

void Retire(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, std::shared_ptr<const void> game_images)
{
   DeviceState& state = GetState(dispatch);
   Hooks::Scope::Guard scope;
   DestroySwapchain(dispatch.device, swapchain, nullptr);
   std::scoped_lock lock(state.mutex);
   state.retired.push_back({swapchain, std::move(game_images)});
}

bool IsRetired(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   return dispatch.frame_generation && GetState(dispatch).GetOwner(swapchain) == Owner::Retired;
}

bool ForgetRetired(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   if (!dispatch.frame_generation)
      return false;
   DeviceState& state = GetState(dispatch);
   std::shared_ptr<const void> game_images; // Destroyed after the lock
   std::scoped_lock lock(state.mutex);
   const auto it = std::ranges::find(state.retired, swapchain, &DeviceState::Retired::swapchain);
   if (it == state.retired.end())
      return false;
   game_images = std::move(it->game_images);
   state.retired.erase(it);
   return true;
}

bool EndsFrame(const DeviceDispatch& dispatch, std::span<const VkSwapchainKHR> swapchains)
{
   // Then the game has left the provider's window: a launcher's, or one that it hides
   constexpr uint32_t MAX_OTHER_PRESENTS = 120;
   if (!dispatch.frame_generation)
      return true;
   DeviceState& state = GetState(dispatch);
   std::scoped_lock lock(state.mutex);
   return state.swapchain == VK_NULL_HANDLE || std::ranges::contains(swapchains, state.swapchain) || state.other_presents > MAX_OTHER_PRESENTS;
}

void UpdateAtPresent(const DeviceDispatch& dispatch, std::span<const VkSwapchainKHR> swapchains)
{
   if (!dispatch.frame_generation || !HasSwapchain(GetState(dispatch)))
   {
      RuntimeInfo info = GetBaseRuntimeInfo();
      std::unique_lock lock(unavailable_mutex);
      info.unavailable_reason = unavailable_reason;
      lock.unlock();
      // Whatever the device lacks, it was made for another choice
      if (IsSelected() && IsRestartPending())
         info.unavailable_reason = PICKED_LATER;
      return PublishRuntimeInfo(info);
   }
   DeviceState& state = GetState(dispatch);
   {
      std::scoped_lock lock(state.mutex);
      const bool is_other = !std::ranges::contains(swapchains, state.swapchain);
      state.other_presents = is_other ? state.other_presents + 1 : 0;
      if (is_other)
         return; // The inputs are of the thread that presents the provider's
   }
   state.pending = {};
   if (const DeviceData* data = Devices::Find(dispatch.device))
   {
      const FrameInfo frame = data->GetFrameInfo();
      state.pending.constants = BuildFrameConstants(frame.resolutions, frame.camera, frame.timing, GetMotionConventions());
   }
   if (!ShouldGenerate() || !MatchesSelection(state.provider->GetType(), GetProvider()))
      return;
   state.pending.depth = FindWritten(dispatch.device, Resources::Database::Scene::DEPTH);
   state.pending.motion_vectors = FindWritten(dispatch.device, Resources::Database::Scene::MOTION_VECTORS);
   state.pending.ui = FindWritten(dispatch.device, Resources::Database::Fg::UI);
   if (state.pending.depth || state.pending.motion_vectors)
      ReportMissingInputs(bool(state.pending.depth), bool(state.pending.motion_vectors));
}

Image FindHudless(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   if (!OwnsSwapchain(dispatch, swapchain))
      return {};
   const DeviceState& state = GetState(dispatch);
   if (!state.pending.depth || !state.pending.motion_vectors)
      return {};
   Image found = FindWritten(dispatch.device, Resources::Database::Fg::HUDLESS);
   return found.extent.width == state.extent.width && found.extent.height == state.extent.height ? found : Image();
}

void SetComposedHudless(const DeviceDispatch& dispatch, const Image& hudless)
{
   GetState(dispatch).pending.hudless = hudless;
}

bool OwnsLatency(const DeviceDispatch& dispatch)
{
   return dispatch.frame_generation && HasSwapchain(GetState(dispatch)) && GetState(dispatch).provider->GetLowLatency();
}

bool PresentsInD3D12(const DeviceDispatch& dispatch)
{
   return dispatch.frame_generation && HasSwapchain(GetState(dispatch)) && GetState(dispatch).provider->GetType() == Type::XeSSFG;
}
} // namespace Vulkan
} // namespace FG
} // namespace Effects
} // namespace Luma
