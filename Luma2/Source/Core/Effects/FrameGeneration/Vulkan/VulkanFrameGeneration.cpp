#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "Compatibility/CompatibilityModule.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Display/Vulkan/VulkanMirror.hpp"
#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameStarts.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Effects/LowLatency/GameFrames.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Settings/Settings.hpp"
#include "System/MonitorDisplay.hpp"
#include "Trace/Trace.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace Vulkan {
// The provider's own semaphore has the value once it has read a present's inputs (PresentResult). Null: the present's queue has read them.
struct InputsRead
{
   VkSemaphore semaphore = VK_NULL_HANDLE;
   uint64_t value = 0;
   bool is_known = true; // PresentResult::knows_read
};

// What a present's provider may still read, until the fence of a submission after it and the provider's own semaphore
struct HeldInputs
{
   std::array<std::shared_ptr<const void>, 5> objects;
   VkFence fence = VK_NULL_HANDLE; // Null when the queue is known to be done with them
   InputsRead read;
};

struct DeviceState
{
   // The driver's own, which the dispatch's call for the other swapchains
   struct Functions
   {
      PFN_vkCreateSwapchainKHR create_swapchain = nullptr;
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
      bool is_reused = false; // The driver has since given the handle to a new swapchain, which is the one that calls with it mean
   };

   enum class Owner : uint8_t
   {
      Driver,
      Provider,
      Retired, // Nobody's: the game has yet to destroy it
   };

   Functions driver;
   std::unique_ptr<Provider> provider;
   std::unique_ptr<FrameStarts> frame_starts; // DLSS-G's, for as long as the provider. Null for the others, and for the 64 bit helper's.
   // At the last present, while DLSS-G generates: the submissions that write the inputs wait for them, and frames start by `frame_starts` with the
   // driver's sleep off
   std::atomic<bool> paces_by_inputs = false;
   std::atomic<bool> has_sleep_mode = false; // Streamline has called SetDriverSleepMode
   std::atomic<bool> sleep_mode_failed = false;
#if DEVELOPMENT
   std::atomic<VkQueue> starting_queue = VK_NULL_HANDLE; // The one whose next submission is the first of a frame (OnGameSubmit)
   std::atomic<double> first_submit_ms = 0.0; // That one's time, until its present
#endif

   std::mutex mutex; // Of the next ones, up to `started_frame_id`
   VkSwapchainKHR swapchain = VK_NULL_HANDLE; // The provider's
   bool is_creating = false; // It, on another thread
   uint32_t other_presents = 0; // In a row, without it
   std::vector<Retired> retired;
   std::map<VkSwapchainKHR, std::vector<VkSemaphore>> split_waits; // By image, of the swapchains presented with others (SplitWaits)
   uint64_t started_frame_id = 0; // The last one, for a game that starts its frames itself (LowLatency::GameFrames)

   std::mutex read_mutex; // Of `last_read`. Also held while waiting for it, so that its semaphore lives until then.
   InputsRead last_read; // The last known one of `held`
   std::atomic<VkQueue> reading_queue = VK_NULL_HANDLE; // The one whose next submission waits for it (WaitBeforeSubmit)
   // `paces_by_inputs`: nothing holds `read_mutex` in a wait then
   std::vector<const void*> unread; // The inputs that a submission mustn't write yet, only compared
   uint32_t late_waits = 0; // For `last_read`: its semaphore has to live
   std::condition_variable reads_changed; // One of those ended, or the present
   std::atomic<uint32_t> presenting_thread = 0; // From when it takes the inputs until `last_read` is theirs
#if DEVELOPMENT
   std::atomic<double> waited_ms = 0.0; // Of the submissions, since the last present
#endif

   // ---- Of the thread that presents the provider's swapchain ----
   HWND window = nullptr;
   VkExtent2D extent = {};
   FrameInputs pending;
   static constexpr uint32_t MAX_IDLE_PRESENTS = 3;
   // In a row, without a generated frame, as DLSS-G pauses without the focus, or without a semaphore for its inputs
   uint32_t idle_presents = MAX_IDLE_PRESENTS;
   bool is_driver_sleep_off = false; // SetDriverSleepMode did so
   uint32_t unpaced_presents = 0; // With a generated frame, in a row, though they could be paced
   bool is_queue_refused = false; // The game presents from a queue without graphics
   std::vector<HeldInputs> held; // Oldest first
   std::vector<VkFence> fences; // Free ones
   bool is_held_late = false; // Suspend's wait for `held` timed out, with no present since
   bool gave_up = false; // The provider doesn't tell when it has read the inputs. Until a new swapchain, or the user turns it on again.
   uint64_t frame_id = 0;
   uint64_t next_frame_id = 0; // The one started after a present, with GameFrames
   double wait_ms = 0.0;
   uint32_t refresh_rate = 0;
   uint32_t refresh_rate_age = 0; // Presents until it's asked again
   RuntimeInfo info;

   Owner GetOwner(VkSwapchainKHR handle)
   {
      std::scoped_lock lock(mutex);
      // A new swapchain can have a retired one's handle
      if (handle != VK_NULL_HANDLE && handle == swapchain)
         return Owner::Provider;
      return std::ranges::any_of(retired, [&](const Retired& entry) { return entry.swapchain == handle && !entry.is_reused; }) ? Owner::Retired : Owner::Driver;
   }
};

namespace {
using Owner = DeviceState::Owner;

std::mutex unavailable_mutex;
std::string unavailable_reason; // Of the last device or swapchain without a provider

#if DEVELOPMENT
// The averages of the last frames. Those of FrameStarts are 0 while it isn't used.
std::atomic<double> current_input_wait_ms = 0.0;
std::atomic<double> current_reflex_sleep_ms = 0.0;
std::atomic<double> current_start_wait_ms = 0.0;
std::atomic<double> current_gpu_queue_ms = 0.0;
constexpr double NO_SLEEP_MODE = -1.0;
std::atomic<double> current_driver_low_latency = NO_SLEEP_MODE; // The last one that the driver took from Streamline: 1 on, 0 off

void RegisterTraceValues()
{
   static std::once_flag once;
   std::call_once(once, [] {
      Trace::RegisterValue("FrameGeneration.InputWaitMs", []() { return current_input_wait_ms.load(); });
      Trace::RegisterValue("FrameGeneration.ReflexSleepMs", []() { return current_reflex_sleep_ms.load(); });
      // How long FrameStarts holds a frame's start back
      Trace::RegisterValue("FrameGeneration.StartWaitMs", []() { return current_start_wait_ms.load(); });
      // From a frame's first submission until the frame before it is over, DLSS-G's reading of its inputs included. 0 or less: the GPU ran dry.
      Trace::RegisterValue("FrameGeneration.GpuQueueMs", []() { return current_gpu_queue_ms.load(); });
      Trace::RegisterValue("FrameGeneration.DriverLowLatency", []() { return current_driver_low_latency.load(); });
   });
}
#endif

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

// What the presented frame's commands tagged. Only Luma's images: the layout of a game image tagged by reference is known in its command buffer only.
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

constexpr uint64_t WAIT_TIMEOUT_NS = 2'000'000'000; // Far longer than a frame

VkResult WaitUntilRead(const DeviceDispatch& dispatch, const InputsRead& read, uint64_t timeout_ns)
{
   const VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &read.semaphore, .pValues = &read.value};
   return read.semaphore ? dispatch.functions.WaitSemaphores(dispatch.device, &wait, timeout_ns) : VK_SUCCESS;
}

// What a submission waits for. After a failure, which is logged, the game goes on: one generated frame can be wrong then, but nothing hangs.
void WaitForInputs(const DeviceDispatch& dispatch, DeviceState& state, const InputsRead& read)
{
#if DEVELOPMENT
   const double start_ms = LowLatency::GetTimeMs();
#endif
   if (const VkResult result = WaitUntilRead(dispatch, read, WAIT_TIMEOUT_NS); result != VK_SUCCESS)
      Log::Warning("FG: the wait until {} has read the frame's inputs failed ({})", GetTypeName(state.provider->GetType()), int32_t(result));
#if DEVELOPMENT
   state.waited_ms += LowLatency::GetTimeMs() - start_ms;
#endif
}

// WaitForInputs for the last known read, without the lock meanwhile
void WaitForLastRead(const DeviceDispatch& dispatch, DeviceState& state, std::unique_lock<std::mutex>& lock)
{
   if (state.reading_queue.load() == VK_NULL_HANDLE)
      return;
   const InputsRead read = state.last_read;
   state.late_waits++;
   lock.unlock();
   WaitForInputs(dispatch, state, read);
   lock.lock();
   state.late_waits--;
   if (state.last_read.semaphore == read.semaphore && state.last_read.value == read.value)
      state.reading_queue = VK_NULL_HANDLE;
   state.reads_changed.notify_all();
}

// The provider has the present, or never gets it: what other threads wait for is known, if anything
void EndTakingInputs(DeviceState& state)
{
   if (state.presenting_thread.load() == 0)
      return;
   std::scoped_lock lock(state.read_mutex);
   state.presenting_thread = 0;
   state.reads_changed.notify_all();
}

// For all of them together. Those that aren't done by then stay for a later ReleaseHeld.
VkResult WaitForHeld(const DeviceDispatch& dispatch, const DeviceState& state, uint64_t timeout_ns)
{
   const auto start = std::chrono::steady_clock::now();
   const auto get_left = [&] { return timeout_ns - std::min(timeout_ns, uint64_t((std::chrono::steady_clock::now() - start) / std::chrono::nanoseconds(1))); };
   for (const HeldInputs& held : state.held)
   {
      VkResult result = held.fence ? dispatch.functions.WaitForFences(dispatch.device, 1, &held.fence, VK_TRUE, get_left()) : VK_SUCCESS;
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
      return held.read.is_known && (!held.fence || dispatch.functions.GetFenceStatus(dispatch.device, held.fence) == VK_SUCCESS) &&
         (!held.read.semaphore || (dispatch.functions.GetSemaphoreCounterValue(dispatch.device, held.read.semaphore, &value) == VK_SUCCESS && value >= held.read.value));
   };
   std::erase_if(state.held, [&](const HeldInputs& held) {
      if (!all && !is_done(held))
         return false;
      if (held.fence)
         state.fences.push_back(held.fence);
      return true;
   });
   if (state.held.empty())
   {
      std::scoped_lock lock(state.read_mutex);
      state.last_read = {};
   }
}

// After the provider's TurnOff worked, which leaves nothing that reads them
void SetUnknownRead(DeviceState& state)
{
   for (HeldInputs& held : state.held)
      held.read.is_known = true;
}

// Null, with a log, when it can't be made or submitted
VkFence SubmitHeldFence(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue)
{
   VkFence fence = VK_NULL_HANDLE;
   VkResult result = VK_SUCCESS;
   if (!state.fences.empty())
   {
      fence = state.fences.back();
      state.fences.pop_back();
      dispatch.functions.ResetFences(dispatch.device, 1, &fence);
   }
   else
   {
      const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      result = dispatch.functions.CreateFence(dispatch.device, &fence_info, nullptr, &fence);
   }
   if (result == VK_SUCCESS)
   {
      const Hooks::Vulkan::QueueCall call(dispatch, queue);
      result = dispatch.functions.QueueSubmit(queue, 0, nullptr, fence);
   }
   if (result == VK_SUCCESS)
      return fence;
   Log::Error("FG: the submission after the present failed ({})", int32_t(result));
   if (fence)
      dispatch.functions.DestroyFence(dispatch.device, fence, nullptr);
   return VK_NULL_HANDLE;
}

constexpr const char* GAVE_UP_REASON = "it doesn't tell when it has read the frame's depth and motion vectors";

// Keeps the inputs alive, and the queue's later work from writing them too early: FSR reads them on the queue before it, for DLSS-G the game's next
// submission waits (WaitBeforeSubmit)
void HoldInputs(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue, const PresentResult& result)
{
   HeldInputs held = {.objects = {state.pending.depth.object, state.pending.motion_vectors.object, state.pending.hudless.object, state.pending.ui.object, state.pending.ui_alpha.object},
      .read = {result.inputs_ready, result.inputs_value, result.knows_read}};
   // Its value comes after those of the earlier presents
   for (HeldInputs& earlier : state.held)
   {
      if (!earlier.read.is_known && held.read.semaphore)
         earlier.read = held.read;
   }
   // Once turned off, the provider gets no inputs
   if (state.gave_up || std::ranges::none_of(held.objects, [](const auto& object) { return object != nullptr; }))
      return;
   held.fence = SubmitHeldFence(dispatch, state, queue);
   if (!held.fence)
   {
      // Without a fence, only a wait tells when they can go
      WaitUntilRead(dispatch, held.read, UINT64_MAX);
      const Hooks::Vulkan::QueueCall call(dispatch, queue, Hooks::Vulkan::QueueCall::Kind::Present);
      dispatch.functions.QueueWaitIdle(queue);
   }
   if (held.read.is_known)
   {
      std::scoped_lock lock(state.read_mutex);
      state.last_read = held.read;
      state.reading_queue = held.read.semaphore ? queue : VkQueue(VK_NULL_HANDLE);
   }
   state.held.push_back(std::move(held));
   // Limits the memory for a provider that never tells
   constexpr ptrdiff_t MAX_UNKNOWN = 8;
   if (std::ranges::count_if(state.held, [](const HeldInputs& entry) { return !entry.read.is_known; }) >= MAX_UNKNOWN)
   {
      state.gave_up = true;
      Log::Warning("FG: {} is off, {}", GetTypeName(state.provider->GetType()), GAVE_UP_REASON);
      if (state.provider->TurnOff())
         SetUnknownRead(state); // Else they stay until its swapchain goes
   }
}

// The one the presented frame was started with, whoever did, or a new one
uint64_t GetGameFrameId(DeviceState& state, const LowLatency::GameFrames::Present& present)
{
   const uint64_t after_present = std::exchange(state.next_frame_id, 0);
   uint64_t id = 0;
   if (present.frame)
      id = present.frame->started_by_present ? after_present : present.frame->fg_id;
   std::scoped_lock lock(state.mutex);
   if (id <= state.frame_id)
   {
      // Not past the frames that the game has started: their own IDs would be too low then, for good. The next one of them moves on by one.
      const bool has_started = state.started_frame_id > state.frame_id;
      id = state.frame_id + 1;
      if (has_started)
         state.started_frame_id = std::max(state.started_frame_id, id + 1);
   }
   state.started_frame_id = std::max(state.started_frame_id, id);
   return id;
}

// The waits before a frame, and its start
void StartFrame(DeviceState& state, uint64_t id)
{
   // Before the provider's, which hold a lock that a new low latency mode needs
   const bool paces = state.paces_by_inputs;
   if (paces)
      state.frame_starts->Wait();
   state.provider->StartFrame(id);
   if (paces)
      state.frame_starts->AddStart(id);
}

void BeginPresent(const DeviceDispatch& dispatch, DeviceState& state)
{
   state.is_held_late = false;
   Provider& provider = *state.provider;
   const FrameInputs& inputs = state.pending;
   const bool has_inputs = inputs.depth && inputs.motion_vectors;
   const bool enabled = ShouldGenerate() && MatchesSelection(provider.GetType(), GetProvider());
   state.gave_up = state.gave_up && enabled;
   const bool requested = enabled && has_inputs && !state.gave_up;
   // The provider owns the swapchain's latency, so its mode follows the setting with generation off too
   const LowLatencyMode mode = requested ? std::max(LowLatency::GetMode(), LowLatencyMode::On) : LowLatency::GetMode();
   // A menu's frame can have no captured inputs. Never recycle its present's ID. FSR starts over when it doesn't count up by one.
   if (provider.GetType() == Type::FsrFg)
      state.frame_id++;
   else if (const std::optional<LowLatency::GameFrames::Present> game_present = LowLatency::GetGameFrames().FindPresent(dispatch.device))
      state.frame_id = GetGameFrameId(state, *game_present);
   else
      state.frame_id = std::max(state.frame_id + 1, inputs.constants.frame_index + 1);
   const Config config = {.generate = requested,
      .generated_frames = ClampGeneratedFrames(GetRequestedGeneratedFrames(), provider.GetCapabilities()),
      .fps_limit = requested ? GetFpsLimit(GetRefreshRate(state)) : 0.f, // Asking Windows takes time
      .debug_view = GetDebugView(provider.GetType())};
   const bool paces = state.paces_by_inputs;
   const bool renews_low_latency = std::exchange(state.is_driver_sleep_off, paces) != paces;
   const bool generate = provider.BeginFrame({
      .config = config,
      .inputs = inputs,
      .frame_id = state.frame_id,
      .low_latency = mode,
      .idle_reason = !enabled ? "frame generation is off" : state.gave_up ? GAVE_UP_REASON
         : !has_inputs                                                    ? "no depth or motion vectors captured"
                                                                          : nullptr,
      .renews_low_latency = renews_low_latency,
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
   info.has_ui = inputs.ui || inputs.ui_alpha;
   info.frames_captured = frames_captured;
}

void EndPresent(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue)
{
   const PresentResult result = state.provider->EndFrame(state.frame_id);
   const bool paces = state.paces_by_inputs;
   const bool is_read_known = state.info.generating && result.generating && result.inputs_ready;
   state.idle_presents = is_read_known ? 0 : std::min(state.idle_presents + 1, DeviceState::MAX_IDLE_PRESENTS);
   if (paces)
   {
      // Before the next frame's wait: another thread's submission can come during it
      HoldInputs(dispatch, state, queue, result);
      EndTakingInputs(state);
   }
   if (paces && state.info.generating && result.inputs_ready)
   {
      state.frame_starts->AddPresent({.frame_id = state.frame_id,
#if DEVELOPMENT
         .submit_ms = state.first_submit_ms.exchange(0.0),
#endif
         .semaphore = result.inputs_ready,
         .value = result.inputs_value});
   }
   else if (state.frame_starts)
      state.frame_starts->Pause();
#if DEVELOPMENT
   state.starting_queue = paces ? queue : VkQueue(VK_NULL_HANDLE);
#endif
   if (const std::optional<LowLatency::GameFrames::Present> game_present = LowLatency::GetGameFrames().FindPresent(dispatch.device); !game_present || game_present->waits)
   {
      uint64_t next = state.frame_id + 1;
      if (game_present)
      {
         std::scoped_lock lock(state.mutex);
         next = std::max(state.frame_id, state.started_frame_id) + 1;
         state.next_frame_id = state.started_frame_id = next;
      }
#if DEVELOPMENT
      const double presented_ms = LowLatency::GetTimeMs();
#endif
      StartFrame(state, next);
#if DEVELOPMENT
      state.wait_ms = std::lerp(state.wait_ms, LowLatency::GetTimeMs() - presented_ms, 0.05);
#endif
   }
   state.info.presented_frames = result.frames;
   state.info.generating = state.info.generating && result.generating;
   state.info.sdk_presented_frames = result.sdk_frames;
   state.info.sdk_status = result.sdk_status;
   if (!paces)
      HoldInputs(dispatch, state, queue, result);
   state.pending = {};
   PublishRuntimeInfo(state.info);
#if DEVELOPMENT
   current_reflex_sleep_ms = state.provider->GetSleepMs();
   if (state.frame_starts)
   {
      current_start_wait_ms = paces ? state.frame_starts->GetWaitMs() : 0.0;
      current_gpu_queue_ms = paces ? state.frame_starts->GetQueueMs() : 0.0;
   }
   current_input_wait_ms = std::lerp(current_input_wait_ms.load(), state.waited_ms.exchange(0.0), 0.05);
#endif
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

void DestroySemaphores(const DeviceDispatch& dispatch, std::span<const VkSemaphore> semaphores)
{
   for (const VkSemaphore semaphore : semaphores)
      dispatch.functions.DestroySemaphore(dispatch.device, semaphore, nullptr);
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

// For another window's swapchain. The provider's can be made or destroyed meanwhile.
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
      if (owner == Owner::Provider)
         EndTakingInputs(state);
      const VkResult submitted = SubmitWaits(dispatch, queue, present);
      return submitted == VK_SUCCESS ? VK_ERROR_OUT_OF_DATE_KHR : submitted;
   }
   if (owner == Owner::Driver)
      return PresentToDriver(dispatch, state, queue, present);
   ReleaseHeld(dispatch, state, false);
   BeginPresent(dispatch, state);
   const VkResult result = state.provider->Present(queue, present);
   if (result != VK_ERROR_DEVICE_LOST)
      EndPresent(dispatch, state, queue);
   else
      EndTakingInputs(state);
   return result;
}

// ---- The dispatch's functions, inside a scope: the providers call the loader ----

DeviceState& GetState(const DeviceDispatch& dispatch)
{
   return *dispatch.frame_generation;
}

VkResult VKAPI_CALL QueuePresent(VkQueue queue, const VkPresentInfoKHR* present)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(queue);
   DeviceState& state = GetState(*dispatch);
   const std::span<const VkSwapchainKHR> swapchains = {present->pSwapchains, present->swapchainCount};
   if (std::ranges::all_of(swapchains, [&](VkSwapchainKHR swapchain) { return state.GetOwner(swapchain) == Owner::Driver; }))
      return PresentToDriver(*dispatch, state, queue, *present);
   VkPresentInfoKHR one = *present;
   std::vector<VkSemaphore> semaphores;
   if (swapchains.size() > 1)
   {
      // The provider's is presented alone, without what the game chained for all of them
      if (const VkResult result = SplitWaits(*dispatch, state, queue, *present, semaphores); result != VK_SUCCESS)
      {
         EndTakingInputs(state);
         return result;
      }
      one.pNext = nullptr;
      one.waitSemaphoreCount = semaphores.empty() ? 0 : 1;
      one.swapchainCount = 1;
   }
   VkResult worst = VK_SUCCESS;
   // The provider's last: DLSS-G goes on with it on its own thread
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

void SetReused(DeviceState& state, VkSwapchainKHR swapchain, bool is_reused)
{
   for (DeviceState::Retired& entry : state.retired)
   {
      if (entry.swapchain == swapchain)
         entry.is_reused = is_reused;
   }
}

VkResult VKAPI_CALL CreateDriverSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* allocator, VkSwapchainKHR* swapchain)
{
   DeviceState& state = GetState(*Hooks::Vulkan::FindDevice(device));
   const VkResult result = state.driver.create_swapchain(device, info, allocator, swapchain);
   if (result == VK_SUCCESS)
   {
      std::scoped_lock lock(state.mutex);
      SetReused(state, *swapchain, true);
   }
   return result;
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

// Null without the provider's swapchain
DeviceState* FindRunning(const DeviceDispatch& dispatch)
{
   DeviceState* const state = dispatch.frame_generation.get();
   if (!state)
      return nullptr;
   std::scoped_lock lock(state->mutex);
   return state->swapchain != VK_NULL_HANDLE ? state : nullptr;
}

VkResult VKAPI_CALL DeviceWaitIdle(VkDevice device)
{
   Hooks::Scope::Guard scope;
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   DeviceState& state = GetState(*dispatch);
   return FindRunning(*dispatch) ? state.provider->WaitIdle() : Hooks::Vulkan::WaitIdle(*dispatch, state.driver.device_wait_idle);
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
   const bool is_provider = state.GetOwner(swapchain) == Owner::Provider;
   // What the handle stands for goes first: once it's destroyed, another thread's new swapchain can have it
   const auto split_waits = [&] {
      std::scoped_lock lock(state.mutex);
      SetReused(state, swapchain, false);
      return state.split_waits.extract(swapchain);
   }();
   if (is_provider)
   {
      const LowLatency::GameFrames::Hold hold(LowLatency::GetGameFrames(), device); // The game's thread can be in the provider's sleep
      if (state.frame_starts)
         state.frame_starts->Stop(); // It waits for the provider's semaphore
      // The provider's semaphore goes with its swapchain, and it can still read the inputs when Suspend's wait was too short
      if (std::ranges::any_of(state.held, [](const HeldInputs& held) { return held.read.semaphore != VK_NULL_HANDLE; }))
      {
         if (const VkResult result = WaitForHeld(*dispatch, state, 3'000'000'000); result != VK_SUCCESS)
            Log::Warning("FG: the wait for the queue before the swapchain goes failed ({})", int32_t(result));
      }
      // First: another thread's submission can be waiting for the semaphore
      std::unique_lock read_lock(state.read_mutex);
      state.last_read = {};
      state.presenting_thread = 0;
      state.reads_changed.notify_all();
      state.reads_changed.wait(read_lock, [&] { return state.late_waits == 0; });
      read_lock.unlock();
      state.provider->DestroySwapchain();
      // It waited for its own work, and its semaphores are gone
      for (HeldInputs& held : state.held)
         held.read = {};
      ReleaseHeld(*dispatch, state, false);
      std::scoped_lock lock(state.mutex);
      state.swapchain = VK_NULL_HANDLE;
      state.paces_by_inputs = false;
      state.idle_presents = DeviceState::MAX_IDLE_PRESENTS;
#if DEVELOPMENT
      current_driver_low_latency = NO_SLEEP_MODE;
#endif
   }
   else
      state.driver.destroy_swapchain(device, swapchain, allocator);
   if (!split_waits.empty())
      DestroySemaphores(*dispatch, split_waits.mapped());
}
} // namespace

DevicePlan::DevicePlan() = default;
DevicePlan::DevicePlan(DevicePlan&&) noexcept = default;
DevicePlan& DevicePlan::operator=(DevicePlan&&) noexcept = default;
DevicePlan::~DevicePlan() = default;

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
      if (const std::string obstacle = plan.provider->FindStartObstacle(properties.vendorID); !obstacle.empty())
      {
         ReportUnavailable(*plan.provider, obstacle);
         continue;
      }
      if (const auto refused = std::ranges::find_first_of(extensions, plan.provider->GetRefusedExtensions(), std::ranges::equal_to{}, [](const char* name) { return std::string_view(name); });
         refused != extensions.end())
      {
         ReportUnavailable(*plan.provider, std::format("the game uses {}", *refused));
         continue;
      }
      plans.push_back(std::move(plan));
   }
   return plans;
}

bool Prepare(DevicePlan& plan, VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance)
{
   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> additions = plan.provider->Prepare(physical_device, instance);
   Compatibility::WatchVulkanNgx();
   if (!additions)
   {
      ReportUnavailable(*plan.provider, additions.error());
      return false;
   }
   plan.additions = std::move(*additions);
   return true;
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
      .create_swapchain = std::exchange(dispatch->create_swapchain, &CreateDriverSwapchain),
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
   if (state->provider->GetType() == Type::DlssG && state->provider->GetLowLatency() == LowLatencyType::Reflex)
      state->frame_starts = std::make_unique<FrameStarts>(*dispatch);
   dispatch->follows_fg_inputs = state->frame_starts != nullptr;
   dispatch->frame_generation = std::move(state);
#if DEVELOPMENT
   RegisterTraceValues();
#endif
   ClearUnavailable();
}

bool HasProvider(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   return dispatch && dispatch->frame_generation;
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
   for (const auto& [swapchain, semaphores] : state.split_waits)
      DestroySemaphores(dispatch, semaphores);
   state.split_waits.clear();
   state.frame_starts.reset();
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
   else if (Display::Swapchain::Vulkan::AsksExclusive(info)) // Luma couldn't replace it
      swapchain = std::unexpected("the game keeps its exclusive fullscreen");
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
   state.gave_up = false;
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
   DeviceState* const state = FindRunning(dispatch);
   if (!state)
      return;
   Hooks::Scope::Guard scope;
   if (state->frame_starts)
      state->frame_starts->Stop();
   if (state->provider->TurnOff())
      SetUnknownRead(*state);
   else
      Log::Warning("FG: {} couldn't be turned off", GetTypeName(state->provider->GetType()));
   // Not vkDeviceWaitIdle: the game's other threads can be using its queues. A swapchain that is replaced comes here twice.
   const VkResult result = WaitForHeld(dispatch, *state, state->is_held_late ? 0 : 2'000'000'000);
   state->is_held_late = result == VK_TIMEOUT;
   if (result != VK_SUCCESS)
      Log::Warning("FG: the wait for {}'s work failed ({})", GetTypeName(state->provider->GetType()), int32_t(result));
   ReleaseHeld(dispatch, *state, result == VK_ERROR_DEVICE_LOST);
   state->pending = {};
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
   DeviceState* const running = FindRunning(dispatch);
   if (!running)
   {
      RuntimeInfo info = GetBaseRuntimeInfo();
      std::unique_lock lock(unavailable_mutex);
      info.unavailable_reason = unavailable_reason;
      lock.unlock();
      // Whatever the device lacks, it was made for another choice
      if (IsSelected() && IsRestartPending())
         info.unavailable_reason = PICKED_LATER;
      if (ShouldGenerate())
      {
         info.has_depth = bool(FindWritten(dispatch.device, Resources::Database::Scene::DEPTH));
         info.has_motion_vectors = bool(FindWritten(dispatch.device, Resources::Database::Scene::MOTION_VECTORS));
         if (info.has_depth || info.has_motion_vectors)
            ReportMissingInputs(info.has_depth, info.has_motion_vectors);
      }
      return PublishRuntimeInfo(info);
   }
   DeviceState& state = *running;
   {
      std::scoped_lock lock(state.mutex);
      const bool is_other = !std::ranges::contains(swapchains, state.swapchain);
      state.other_presents = is_other ? state.other_presents + 1 : 0;
      if (is_other)
         return; // The inputs are of the thread that presents the provider's
   }
   bool can_pace = state.frame_starts && ShouldGenerate() && MatchesSelection(Type::DlssG, GetProvider()) && !state.gave_up;
#if DEVELOPMENT
   can_pace = can_pace && Settings::Get(Keys::FG_PACE_BY_INPUTS);
#endif
   const bool paces = can_pace && state.has_sleep_mode && state.idle_presents < DeviceState::MAX_IDLE_PRESENTS;
   // With another version of Streamline: the driver sleeps then, and the first submission after a present waits (WaitBeforeSubmit)
   constexpr uint32_t REPORTED_PRESENTS = 30; // The first ones after a pause aren't paced yet
   if (paces)
      state.unpaced_presents = 0;
   else if (can_pace && state.info.generating && ++state.unpaced_presents == REPORTED_PRESENTS)
      Log::Info("FG DLSS-G: frames start by the driver's low latency alone, Streamline {}", state.has_sleep_mode ? "doesn't tell when it has read their inputs" : "didn't ask Luma for the driver's");
   if (paces || state.paces_by_inputs)
   {
      // Maybe no submission has: what Luma does at the present can write them
      std::unique_lock lock(state.read_mutex);
      WaitForLastRead(dispatch, state, lock);
      if (paces)
         state.presenting_thread = GetCurrentThreadId(); // Another thread's submission can come before this present's inputs are found: they're mostly the last one's
   }
   state.paces_by_inputs = paces;
   state.pending = {};
   if (const DeviceData* data = Devices::Find(dispatch.device))
   {
      const FrameInfo frame = data->GetPresentedFrameInfo();
      state.pending.constants = BuildFrameConstants(frame.resolutions, frame.camera, frame.timing, GetMotionConventions());
   }
   if (!ShouldGenerate() || !MatchesSelection(state.provider->GetType(), GetProvider()))
   {
      EndTakingInputs(state);
      return;
   }
   state.pending.depth = FindWritten(dispatch.device, Resources::Database::Scene::DEPTH);
   state.pending.motion_vectors = FindWritten(dispatch.device, Resources::Database::Scene::MOTION_VECTORS);
   state.pending.ui = FindWritten(dispatch.device, Resources::Database::Fg::UI);
   if (state.provider->GetType() == Type::DlssG)
      state.pending.ui_alpha = FindWritten(dispatch.device, Resources::Database::Fg::UI_ALPHA);
   if (state.pending.depth || state.pending.motion_vectors)
      ReportMissingInputs(bool(state.pending.depth), bool(state.pending.motion_vectors));
   if (paces)
   {
      std::scoped_lock lock(state.read_mutex);
      state.unread = {state.pending.depth.object.get(), state.pending.motion_vectors.object.get(), state.pending.ui.object.get(), state.pending.ui_alpha.object.get()};
      for (const HeldInputs& held : state.held)
      {
         for (const std::shared_ptr<const void>& object : held.objects)
            state.unread.push_back(object.get());
      }
   }
}

void WaitBeforeSubmit(const DeviceDispatch& dispatch, VkQueue queue)
{
   DeviceState* const state = dispatch.frame_generation.get();
   if (!state || state->reading_queue.load() != queue)
      return;
   std::scoped_lock lock(state->read_mutex);
   if (state->reading_queue.load() != queue)
      return;
   WaitForInputs(dispatch, *state, state->last_read);
   state->reading_queue = VK_NULL_HANDLE;
}

bool WaitsForWrites(const DeviceDispatch& dispatch)
{
   const DeviceState* const state = dispatch.frame_generation.get();
   return state && state->paces_by_inputs.load() && (state->reading_queue.load() != VK_NULL_HANDLE || state->presenting_thread.load() != 0);
}

void WaitBeforeWrites(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers)
{
   DeviceState& state = GetState(dispatch);
   std::unique_lock lock(state.read_mutex);
   if (!Resources::Database::Vulkan::MayWrite(dispatch, command_buffers, state.unread))
      return;
   // Not the presenting thread, for itself: another layer's work
   if (const uint32_t presenting = state.presenting_thread; presenting != 0 && presenting != GetCurrentThreadId())
   {
#if DEVELOPMENT
      const double start_ms = LowLatency::GetTimeMs();
#endif
      if (!state.reads_changed.wait_for(lock, std::chrono::nanoseconds(WAIT_TIMEOUT_NS), [&] { return state.presenting_thread == 0; }))
      {
         Log::Warning("FG: a submission didn't wait any longer for the end of the present that reads what it writes");
         state.presenting_thread = 0; // For the next ones
         state.reads_changed.notify_all();
      }
#if DEVELOPMENT
      state.waited_ms += LowLatency::GetTimeMs() - start_ms;
#endif
   }
   WaitForLastRead(dispatch, state, lock);
}

#if DEVELOPMENT
void OnGameSubmit(const DeviceDispatch& dispatch, VkQueue queue)
{
   DeviceState* const state = dispatch.frame_generation.get();
   if (state && state->starting_queue.load() == queue && state->starting_queue.exchange(VK_NULL_HANDLE) == queue)
      state->first_submit_ms = LowLatency::GetTimeMs();
}
#endif

VkResult SetDriverSleepMode(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, const VkLatencySleepModeInfoNV* info)
{
   constexpr VkLatencySleepModeInfoNV OFF = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV};
   DeviceState& state = GetState(dispatch);
   state.has_sleep_mode = true;
   const VkLatencySleepModeInfoNV* const sent = (state.paces_by_inputs ? &OFF : info);
   const VkResult result = dispatch.functions.SetLatencySleepModeNV(dispatch.device, swapchain, sent);
   const bool is_on = sent && sent->lowLatencyMode; // Null turns all of it off
   const bool failed = result != VK_SUCCESS;
#if DEVELOPMENT
   if (!failed && current_driver_low_latency.exchange(is_on) != double(is_on))
      Log::Info("FG DLSS-G: the driver's low latency is {}, Streamline's is {}", is_on ? "on" : "off", info && info->lowLatencyMode ? "on" : "off");
#endif
   if (state.sleep_mode_failed.exchange(failed) != failed && failed)
      Log::Warning("FG DLSS-G: the driver didn't turn its low latency {} ({})", is_on ? "on" : "off", int32_t(result));
   return result;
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
   const DeviceState* const state = FindRunning(dispatch);
   return state && state->provider->GetLowLatency();
}

uint64_t StartGameFrame(const DeviceDispatch& dispatch)
{
   DeviceState* const state = FindRunning(dispatch);
   if (!state)
      return 0;
   uint64_t id = 0;
   if (state->provider->GetType() != Type::FsrFg) // Its IDs count the presents
   {
      std::scoped_lock lock(state->mutex);
      id = ++state->started_frame_id;
   }
   StartFrame(*state, id);
   return id;
}

LatencyInfo GetLatencyInfo(const DeviceDispatch& dispatch)
{
   DeviceState* const state = FindRunning(dispatch);
   if (!state)
      return {};
   return {.latency_ms = state->provider->GetLatencyMs(), .wait_ms = state->wait_ms};
}

bool PresentsInD3D12(const DeviceDispatch& dispatch)
{
   const DeviceState* const state = FindRunning(dispatch);
   return state && state->provider->GetType() == Type::XeSSFG;
}
} // namespace Vulkan
} // namespace FG
} // namespace Effects
} // namespace Luma
