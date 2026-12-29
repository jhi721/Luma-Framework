#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"

#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <mutex>
#include <ranges>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Effects/FrameGeneration/FGBridgeProcess.hpp"
#include "Effects/FrameGeneration/FramePacing.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanSharedImages.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Resources/Vulkan/VulkanImports.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "System/Modules.hpp"
#include "System/MonitorDisplay.hpp"

// Frame generation of 32 bit games: FSR and DLSS run in the x64 helper (FGBridgeProtocol.hpp), in D3D12. The game gets images of Luma's own for the
// swapchain, and threads of Luma's show them and the generated ones in the real one. Frames are presented without generated ones while the helper
// starts, and once it failed.
namespace Luma::Effects::FG::Vulkan {
namespace {
namespace Imports = Luma::Resources::Imports::Vulkan;
using Bridge::HelperStatus;
using Bridge::SLOTS;
using Hooks::Vulkan::QueueCall;
using LowLatency::GetTimeMs;
using LowLatency::SleepUntil;

constexpr uint32_t MIN_REAL_IMAGES = 4;
constexpr uint32_t RECORDINGS = 8; // Of the presenter
constexpr uint64_t MS = 1'000'000; // In ns
// How long the game's thread waits for the frames still to be shown. Windows ends work that keeps the GPU longer, so later ones wait for something.
constexpr uint64_t MAX_WAIT_NS = 2000 * MS;
// How long the game doesn't get an image while as many frames as there are slots wait to be shown. Then it does: they can wait for its own next step.
constexpr double MAX_AHEAD_MS = 1000.0;
constexpr VkImageSubresourceRange WHOLE = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

// The driver's
struct Driver
{
   PFN_vkCreateSwapchainKHR create_swapchain = nullptr;
   PFN_vkDestroySwapchainKHR destroy_swapchain = nullptr;
   PFN_vkGetSwapchainImagesKHR get_swapchain_images = nullptr;
   PFN_vkQueuePresentKHR queue_present = nullptr;
   PFN_vkAcquireNextImageKHR acquire_next_image = nullptr;
   PFN_vkDeviceWaitIdle device_wait_idle = nullptr;
   PFN_vkSetHdrMetadataEXT set_hdr_metadata = nullptr;
};

// One that a thread of Luma's uses
struct OwnQueue
{
   VkQueue queue = VK_NULL_HANDLE;
   uint32_t family = 0;
   std::mutex mutex; // Of its calls. Innermost, but for the game's vkDeviceWaitIdle.
};

// What the helper's generator and its textures are made for
struct HelperInputs
{
   uint32_t depth_width = 0, depth_height = 0, motion_vectors_width = 0, motion_vectors_height = 0;
   DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN, motion_vectors_format = DXGI_FORMAT_UNKNOWN, ui_format = DXGI_FORMAT_UNKNOWN;
   bool inverted_depth = false;
   uint32_t generated_frames = 1;

   bool operator==(const HelperInputs&) const = default;
};

// The helper with everything it shares, for one HelperInputs. The frames it generates for hold it too.
struct Helper : Bridge::Process
{
   HelperInputs inputs;
   Imports::AllocatedImage textures[SLOTS][Bridge::TEXTURE_COUNT];
   // The helper's: the second one reads UINT64_MAX once it's gone, so only the CPU waits for it
   Imports::Semaphore fence_in, fence_out;

   ~Helper() { End(); }

   void End() { Process::End(&CloseHandles); }

   Imports::ImageDesc GetDesc(uint32_t texture) const
   {
      if (texture == Bridge::DEPTH)
         return GetSharedImageDesc(DXGI_FORMAT(message->depth_format), {message->input_width, message->input_height});
      if (texture == Bridge::MOTION_VECTORS)
         return GetSharedImageDesc(DXGI_FORMAT(message->motion_vectors_format), {message->motion_vectors_width, message->motion_vectors_height});
      if (texture == Bridge::UI)
         return GetSharedImageDesc(DXGI_FORMAT(message->ui_format), {message->width, message->height});
      return GetSharedImageDesc(DXGI_FORMAT(message->format), {message->width, message->height});
   }

   // Once it's ready. False with a line in the log when the device can't.
   bool Import(const std::shared_ptr<Imports::Owner>& owner)
   {
      const auto fail = [&](const Imports::AllocationError& error) {
         Log::Error("FG bridge: the helper's textures and fences couldn't be imported ({}, {})", error.step, int32_t(error.result));
         return false;
      };
      for (uint32_t slot = 0; slot < SLOTS; slot++)
      {
         for (uint32_t i = 0; i < Bridge::TEXTURE_COUNT; i++)
         {
            if (!Bridge::IsUsed(*message, i))
               continue;
            auto imported = Imports::ImportImage(owner, Imports::TakeHandle(message->textures[slot][i]), GetDesc(i));
            if (!imported)
               return fail(imported.error());
            textures[slot][i] = std::move(*imported);
         }
      }
      auto in = Imports::ImportFence(owner, Imports::TakeHandle(message->fence_in));
      if (!in)
         return fail(in.error());
      auto out = Imports::ImportFence(owner, Imports::TakeHandle(message->fence_out));
      if (!out)
         return fail(out.error());
      fence_in = std::move(*in);
      fence_out = std::move(*out);
      return true;
   }

private:
   // Those that the helper gave this process and that weren't imported
   static void CloseHandles(Bridge::Message& message)
   {
      for (auto& slot : message.textures)
      {
         for (uint64_t& texture : slot)
            Imports::TakeHandle(texture);
      }
      Imports::TakeHandle(message.fence_in);
      Imports::TakeHandle(message.fence_out);
   }
};

enum class DrawState : uint8_t
{
   Drawn,
   Failed, // With the device
   Unfinished, // Its swapchain went first
};

struct SubmittedFrame
{
   uint64_t n = 0;
   uint32_t image = 0;
   uint32_t generated = 0;
   std::shared_ptr<Helper> helper; // Null without generated frames
   DrawState state = DrawState::Drawn; // By the watcher. Nothing of a frame that isn't drawn may be used.
   double done_ms = 0.0; // When its generated frames were done, or the frame itself without any
};

VkImageMemoryBarrier MakeBarrier(VkImage image, VkAccessFlags from_access, VkImageLayout from, VkAccessFlags to_access, VkImageLayout to)
{
   return {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = from_access,
      .dstAccessMask = to_access,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = WHOLE};
}

// One swapchain. Three threads: the game's one hands its frames over, a watcher takes the time each one was done at, and a presenter shows them.
class Output
{
public:
   Output(const DeviceDispatch& dispatch, std::shared_ptr<const Hooks::Vulkan::InstanceDispatch> instance, const Driver& driver, OwnQueue& present_queue, OwnQueue& acquire_queue)
       : dispatch(dispatch), instance(std::move(instance)), functions(dispatch.functions), driver(driver), owner(Resources::Database::Vulkan::GetOwner(dispatch)), present_queue(present_queue), acquire_queue(acquire_queue)
   {
   }

   ~Output()
   {
      Close();
      for (const VkCommandPool pool : input_pools)
         functions.DestroyCommandPool(dispatch.device, pool, nullptr);
   }

   Output(const Output&) = delete;
   Output& operator=(const Output&) = delete;

   // Ends the threads and destroys the driver's swapchain. As a driver's own, it doesn't wait for the game's work, which can need a value that the game
   // only signals after this: what that work uses stays until HasEnded.
   void Close()
   {
      if (std::exchange(is_closed, true))
         return;
      if (helper)
         StopHelper(); // Also waits until the frames are shown
      else
         WaitUntilShown();
      {
         const std::scoped_lock lock(mutex);
         quits = true;
      }
      changed.notify_all();
      for (std::thread* const thread : {&watcher, &presenter})
      {
         if (thread->joinable())
            thread->join();
      }
      for (OwnQueue* const own : {&present_queue, &acquire_queue})
      {
         const std::scoped_lock lock(own->mutex);
         functions.QueueWaitIdle(own->queue);
      }
      for (const Recording& recording : recordings)
      {
         functions.DestroyCommandPool(dispatch.device, recording.pool, nullptr);
         functions.DestroySemaphore(dispatch.device, recording.acquired, nullptr);
      }
      driver.destroy_swapchain(dispatch.device, swapchain, nullptr);
      for (const VkSemaphore semaphore : copied)
         functions.DestroySemaphore(dispatch.device, semaphore, nullptr);
      for (const SubmittedFrame& frame : unfinished_frames)
      {
         if (frame.helper)
            frame.helper->End(); // Its textures stay
      }
   }

   // Whether the GPU is done with everything it was given. After Close.
   bool HasEnded() const { return unfinished_frames.empty() || Wait(rendered, unfinished_frames.back().n, 0) != VK_TIMEOUT; }

   // The error, empty when it's there
   std::string Create(const VkSwapchainCreateInfoKHR& info, HWND game_window, const LUID& game_adapter)
   {
      VkSurfaceCapabilitiesKHR surface = {};
      VkBool32 can_present = VK_FALSE;
      if (!instance->get_physical_device_surface_capabilities || !instance->get_physical_device_surface_support ||
         instance->get_physical_device_surface_capabilities(dispatch.physical_device, info.surface, &surface) != VK_SUCCESS ||
         instance->get_physical_device_surface_support(dispatch.physical_device, present_queue.family, info.surface, &can_present) != VK_SUCCESS)
         return "the surface can't be asked what it presents";
      if (!can_present || !(surface.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
         return "the surface can't present from another queue";
      window = game_window;
      adapter = game_adapter;
      extent = info.imageExtent;
      format = info.imageFormat;
      hdr = info.imageColorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT;
      if (hdr)
         max_nits = System::Display::Query(window).peak_nits;
      if (!Imports::CanImport(*instance, dispatch.physical_device, GetSharedImageDesc(GetSharedFormat(format), extent)))
         return std::format("the device can't share its images of {}x{} with the 64 bit helper (VkFormat {})", extent.width, extent.height, int32_t(format));

      // Before the swapchain, which retires the old one even when this fails
      auto game_images = CreateGameImages(owner, info, {dispatch.graphics_queue_family, present_queue.family});
      if (!game_images)
         return std::move(game_images.error());
      images = std::move(*game_images);
      free_images.assign_range(std::views::iota(0u, uint32_t(images.size())));
      auto rendered_timeline = Imports::CreateTimeline(owner), shown_timeline = Imports::CreateTimeline(owner);
      if (!rendered_timeline || !shown_timeline || !CreateCommands())
         return "its commands couldn't be made";
      rendered = std::move(*rendered_timeline);
      presented = std::move(*shown_timeline);

      VkSwapchainCreateInfoKHR real = info;
      real.minImageCount = std::max(info.minImageCount, MIN_REAL_IMAGES);
      if (surface.maxImageCount != 0)
         real.minImageCount = std::min(real.minImageCount, surface.maxImageCount);
      real.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      real.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE; // Only the presenter's
      real.queueFamilyIndexCount = 0;
      real.pQueueFamilyIndices = nullptr;
      if (const VkResult result = driver.create_swapchain(dispatch.device, &real, nullptr, &swapchain); result != VK_SUCCESS)
      {
         swapchain = VK_NULL_HANDLE;
         return std::format("the driver refused its swapchain ({})", int32_t(result));
      }
      uint32_t count = 0;
      driver.get_swapchain_images(dispatch.device, swapchain, &count, nullptr);
      real_images.resize(count);
      driver.get_swapchain_images(dispatch.device, swapchain, &count, real_images.data());
      for (uint32_t i = 0; i < count; i++)
      {
         if (!CreateBinarySemaphore(copied.emplace_back(VK_NULL_HANDLE)))
            return "its commands couldn't be made";
      }
      watcher = std::thread(&Output::Watch, this);
      presenter = std::thread(&Output::Show, this);
      return {};
   }

   VkSwapchainKHR GetSwapchain() const { return swapchain; }

   VkResult GetImages(uint32_t* count, VkImage* result) const { return ListImages(images, count, result); }

   // The one that was freed first
   VkResult Acquire(uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index)
   {
      // A present is the first to tell of a resize: some games only take it from there, and others only from here
      if (const VkResult result = present_result; result < VK_SUCCESS && (result != VK_ERROR_OUT_OF_DATE_KHR || told_out_of_date))
         return result;
      constexpr uint64_t LONGEST_NS = 3'600'000 * MS;
      {
         const double end_ms = GetTimeMs() + double(std::min(timeout, LONGEST_NS)) / double(MS);
         std::unique_lock lock(mutex);
         while (free_images.empty() || (!HasFreeSlot() && GetTimeMs() - progress_ms < MAX_AHEAD_MS))
         {
            const double left_ms = end_ms - GetTimeMs();
            if (left_ms <= 0.0)
               return timeout == 0 ? VK_NOT_READY : VK_TIMEOUT;
            changed.wait_for(lock, std::chrono::duration<double, std::milli>(std::min(left_ms, 50.0))); // MAX_AHEAD_MS passes without a change
         }
         *index = free_images.front();
         free_images.pop_front();
      }
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .signalSemaphoreCount = semaphore ? 1u : 0u, .pSignalSemaphores = &semaphore};
      const auto signal = [&] {
         const std::scoped_lock lock(acquire_queue.mutex);
         return functions.QueueSubmit(acquire_queue.queue, 1, &submit, fence);
      };
      const VkResult result = signal();
      if (result != VK_SUCCESS)
      {
         const std::scoped_lock lock(mutex);
         free_images.push_front(*index);
      }
      return result;
   }

   // Whether the next present's frame is one to generate from. Else why not.
   bool Tag(Type& type, Capabilities& capabilities, const FrameRequest& frame)
   {
      tagged = {};
      debug_view = frame.config.debug_view;
      if (!frame.config.generate)
      {
         idle_reason.clear();
         if (!ShouldGenerate())
         {
            Suspend(); // Turning it on again is another try
         }
         return false;
      }
      if (failed)
         return false; // With the reason it has
      if (GetForegroundWindow() != GetAncestor(window, GA_ROOT))
      {
         idle_reason = "The game's window isn't in front";
         return false;
      }
      if (helper && !Poll(type, capabilities))
         return false;

      const FrameInputs& inputs = frame.inputs;
      const HelperInputs wanted = {
         .depth_width = inputs.depth.extent.width,
         .depth_height = inputs.depth.extent.height,
         .motion_vectors_width = inputs.motion_vectors.extent.width,
         .motion_vectors_height = inputs.motion_vectors.extent.height,
         .depth_format = GetSharedFormat(inputs.depth.format),
         .motion_vectors_format = GetSharedFormat(inputs.motion_vectors.format),
         .ui_format = GetUiFormat(type, inputs),
         .inverted_depth = inputs.constants.inverted_depth,
         .generated_frames = std::min(ClampGeneratedFrames(frame.config.generated_frames, capabilities), Bridge::MAX_GENERATED),
      };
      if (!helper || helper->inputs != wanted)
      {
         StartHelper(type, wanted, inputs);
         return false;
      }
      if (!helper->fence_out.handle)
         return false; // Starting
      tagged = {.helper = helper, .inputs = &inputs};
      idle_reason.clear();
      return true;
   }

   VkResult Present(VkQueue queue, const VkPresentInfoKHR& present)
   {
      SubmittedFrame frame = {.n = next_frame, .image = present.pImageIndices[0], .helper = std::move(tagged.helper)};
      {
         const std::scoped_lock lock(mutex);
         if (shown + 1 == next_frame)
            progress_ms = GetTimeMs();
         if (!HasFreeSlot())
            frame.helper.reset(); // Its commands and textures are in use
      }
      const uint32_t slot = uint32_t(frame.n % SLOTS);
      const bool has_hudless = frame.helper && tagged.inputs->hudless;
      const bool has_ui = has_hudless && frame.helper->inputs.ui_format != DXGI_FORMAT_UNKNOWN && GetSharedUiFormat(*tagged.inputs) == frame.helper->inputs.ui_format;
      // The slot's last frame was shown, so its commands ran
      if (frame.helper && !RecordInputs(input_commands[slot], *frame.helper, slot, frame.image, *tagged.inputs, has_hudless, has_ui))
         frame.helper.reset();

      const std::array signals = {rendered.handle, frame.helper ? frame.helper->fence_in.handle : VkSemaphore(VK_NULL_HANDLE)};
      const std::array values = {frame.n, frame.n};
      const uint32_t signal_count = frame.helper ? 2 : 1;
      const VkTimelineSemaphoreSubmitInfo timeline = {
         .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = signal_count, .pSignalSemaphoreValues = values.data()};
      const std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .pNext = &timeline,
         .waitSemaphoreCount = present.waitSemaphoreCount,
         .pWaitSemaphores = present.pWaitSemaphores,
         .pWaitDstStageMask = stages.data(),
         .commandBufferCount = frame.helper ? 1u : 0u,
         .pCommandBuffers = &input_commands[slot],
         .signalSemaphoreCount = signal_count,
         .pSignalSemaphores = signals.data()};
      const auto submit_frame = [&] {
         const QueueCall call(dispatch, queue);
         return functions.QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
      };
      if (const VkResult result = submit_frame(); result != VK_SUCCESS)
      {
         const std::scoped_lock lock(mutex);
         free_images.push_back(frame.image);
         return result;
      }
      if (frame.helper)
      {
         // The slot's last frame was shown: the helper is done with its message
         Bridge::FrameMessage& message = frame.helper->message->slots[slot];
         message = {.n = frame.n, .has_hudless = has_hudless, .has_ui = has_ui, .max_nits = max_nits, .debug_view = debug_view, .constants = tagged.inputs->constants};
         message.constants.reset |= last_generated_frame + 1 != frame.n;
         ReleaseSemaphore(frame.helper->frames.Get(), 1, nullptr);
         frame.generated = frame.helper->inputs.generated_frames;
         last_generated_frame = frame.n;
      }
      presented_frames = 1 + frame.generated;
      {
         const std::scoped_lock lock(mutex);
         next_frame++;
         submitted_frames.push_back(std::move(frame));
      }
      changed.notify_all();
      const VkResult result = present_result; // Of an earlier one
      told_out_of_date = result == VK_ERROR_OUT_OF_DATE_KHR;
      return result;
   }

   uint32_t GetPresentedFrames() const { return presented_frames; }

   const std::string& GetIdleReason() const { return idle_reason; }

   void Suspend()
   {
      StopHelper();
      failed = false; // The next frames try again
   }

   void WaitUntilShown()
   {
      std::unique_lock lock(mutex);
      changed.wait_for(lock, std::chrono::nanoseconds(MAX_WAIT_NS), [this] { return shown + 1 >= next_frame; });
   }

   void SetHdrMetadata(const VkHdrMetadataEXT& metadata)
   {
      max_nits = metadata.maxLuminance;
      if (!driver.set_hdr_metadata)
         return;
      WaitUntilShown(); // Not between a frame's presents
      driver.set_hdr_metadata(dispatch.device, 1, &swapchain, &metadata);
   }

private:
   struct Recording
   {
      VkCommandPool pool = VK_NULL_HANDLE;
      VkCommandBuffer commands = VK_NULL_HANDLE;
      VkSemaphore acquired = VK_NULL_HANDLE; // The real image is
      uint64_t value = 0; // Of `presented`, once it ran
   };

   struct Tagged
   {
      std::shared_ptr<Helper> helper;
      const FrameInputs* inputs = nullptr; // The coordinator's, until its present ends
   };

   bool CreateBinarySemaphore(VkSemaphore& semaphore) const
   {
      const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      return functions.CreateSemaphore(dispatch.device, &info, nullptr, &semaphore) == VK_SUCCESS;
   }

   bool CreateCommands()
   {
      for (Recording& recording : recordings)
      {
         if (Hooks::Vulkan::CreateCommandBuffer(dispatch, present_queue.family, recording.pool, recording.commands) != VK_SUCCESS || !CreateBinarySemaphore(recording.acquired))
            return false;
      }
      for (uint32_t slot = 0; slot < SLOTS; slot++)
      {
         if (Hooks::Vulkan::CreateCommandBuffer(dispatch, dispatch.graphics_queue_family, input_pools[slot], input_commands[slot]) != VK_SUCCESS)
            return false;
      }
      return true;
   }

   bool Begin(VkCommandBuffer commands) const
   {
      const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      return functions.BeginCommandBuffer(commands, &begin) == VK_SUCCESS;
   }

   // VK_TIMEOUT while it doesn't have the value
   VkResult Wait(const Imports::Semaphore& semaphore, uint64_t value, uint64_t timeout = UINT64_MAX) const
   {
      const VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &semaphore.handle, .pValues = &value};
      return functions.WaitSemaphores(dispatch.device, &wait, timeout);
   }

   // With the mutex. Whether the last frame with this one's slot was shown, which frees the slot's textures and commands.
   bool HasFreeSlot() const { return shown + SLOTS > next_frame; }

   // ---- The helper, on the game's thread ----

   // Frames stay without generated ones until the user, a new swapchain or a restart tries again
   void Fail(const std::string& reason)
   {
      StopHelper();
      failed = true;
      idle_reason = std::format("It's off: {}", reason);
      Notifications::Post(Notifications::Kind::Warning, std::format("Frame generation is off: {}", reason));
   }

   void StopHelper()
   {
      tagged = {};
      if (!helper)
         return;
      // The frames handed over can still need its textures
      WaitUntilShown();
      helper.reset();
   }

   void StartHelper(Type type, const HelperInputs& wanted, const FrameInputs& inputs)
   {
      StopHelper();
      idle_reason = "Luma-Upscaler.exe is starting";
      if (Bridge::IsHelperEnding())
         return; // A later frame starts it
      for (const Image* const input : {&inputs.depth, &inputs.motion_vectors})
      {
         const VkExtent2D size = {input->extent.width, input->extent.height};
         if (!Imports::CanImport(*instance, dispatch.physical_device, GetSharedImageDesc(GetSharedFormat(input->format), size)))
            return Fail(std::format("the device can't share {} of {}x{} with the 64 bit helper (VkFormat {})", input == &inputs.depth ? "depth" : "motion vectors", size.width, size.height, int32_t(input->format)));
      }
      auto started = std::make_shared<Helper>();
      started->inputs = wanted;
      started->type = type;
      if (!started->CreateMessage(adapter))
         return Fail("Windows refused its shared memory");
      Bridge::Message& message = *started->message;
      message.width = extent.width;
      message.height = extent.height;
      message.format = GetSharedFormat(format);
      message.input_width = wanted.depth_width;
      message.input_height = wanted.depth_height;
      message.motion_vectors_width = wanted.motion_vectors_width;
      message.motion_vectors_height = wanted.motion_vectors_height;
      message.depth_format = wanted.depth_format;
      message.motion_vectors_format = wanted.motion_vectors_format;
      message.hdr = hdr;
      message.inverted_depth = wanted.inverted_depth;
      message.generated_frames = wanted.generated_frames;
      message.ui_format = wanted.ui_format;
      if (!started->Launch())
         return Fail("Luma-Upscaler.exe couldn't start");
      helper = std::move(started);
      Log::Info("FG bridge: started the helper (process {}) for {}, {}x{}, {} generated per rendered frame", GetProcessId(helper->process.Get()), GetTypeName(type), extent.width, extent.height, wanted.generated_frames);
   }

   // False if the helper can't be used in this frame
   bool Poll(Type& type, Capabilities& capabilities)
   {
      std::string reason;
      const HelperStatus status = helper->Poll(capabilities, reason);
      if (status == HelperStatus::Ready)
      {
         if (helper->fence_out.handle || helper->Import(owner))
            return true;
         Fail("the graphics driver refused the helper's textures, see Luma.log");
      }
      else if (status == HelperStatus::Refused && type == Type::DlssG && GetProvider() == FG::Provider::Auto && Bridge::HasFiles(Type::FsrFg))
      {
         Log::Info("FG bridge: DLSS-G could not start, using FSR FG (see Luma-FrameGeneration.log)");
         StopHelper();
         type = Type::FsrFg;
         capabilities = {};
      }
      else if (status != HelperStatus::Starting)
         Fail(reason);
      return false;
   }

   // Unknown for a UI that DLSS-G or the helper can't use
   DXGI_FORMAT GetSharedUiFormat(const FrameInputs& inputs)
   {
      const Image& ui = inputs.ui;
      if (!inputs.hudless || !ui || ui.extent.width != extent.width || ui.extent.height != extent.height || !(ui.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !GetOptions().ui_premultiplied_alpha)
         return DXGI_FORMAT_UNKNOWN;
      if (ui.format != checked_ui_format)
      {
         checked_ui_format = ui.format;
         shared_ui_format = GetSharedFormat(ui.format);
         if (shared_ui_format == DXGI_FORMAT_R10G10B10A2_UNORM || !Imports::CanImport(*instance, dispatch.physical_device, GetSharedImageDesc(shared_ui_format, extent)))
            shared_ui_format = DXGI_FORMAT_UNKNOWN;
      }
      return shared_ui_format;
   }

   // Only DLSS-G takes the UI. A frame without one doesn't make the helper start again.
   DXGI_FORMAT GetUiFormat(Type type, const FrameInputs& inputs)
   {
      if (type != Type::DlssG)
         return DXGI_FORMAT_UNKNOWN;
      const DXGI_FORMAT given = GetSharedUiFormat(inputs);
      return given == DXGI_FORMAT_UNKNOWN && helper ? helper->inputs.ui_format : given;
   }

   // Copies what the helper needs, on the game's queue
   bool RecordInputs(VkCommandBuffer commands, const Helper& generator, uint32_t slot, uint32_t image, const FrameInputs& inputs, bool has_hudless, bool has_ui)
   {
      if (!Begin(commands))
         return false;
      constexpr VkImageLayout REST = Resources::Allocator::Vulkan::REST_LAYOUT;
      const auto& textures = generator.textures[slot];
      // The frame is in the layout of GetPresentLayout
      std::vector<SharedCopy> copies = {{images[image].handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, textures[Bridge::FRAME].handle, extent},
         {inputs.depth.image, REST, textures[Bridge::DEPTH].handle, {inputs.depth.extent.width, inputs.depth.extent.height}},
         {inputs.motion_vectors.image, REST, textures[Bridge::MOTION_VECTORS].handle, {inputs.motion_vectors.extent.width, inputs.motion_vectors.extent.height}}};
      if (has_hudless)
         copies.push_back({inputs.hudless.image, REST, textures[Bridge::HUDLESS].handle, extent});
      if (has_ui)
         copies.push_back({inputs.ui.image, REST, textures[Bridge::UI].handle, extent});
      // What the slot's textures had was shown already, so it can be lost
      std::vector<VkImage> others;
      for (const Imports::AllocatedImage& texture : textures)
      {
         if (texture.handle && !std::ranges::contains(copies, texture.handle, &SharedCopy::target))
            others.push_back(texture.handle);
      }
      CopyToShared(functions, commands, dispatch.graphics_queue_family, copies, others);
      return functions.EndCommandBuffer(commands) == VK_SUCCESS;
   }

   // ---- The threads ----

   // The next of `frames`, false once the output goes
   bool Take(std::deque<SubmittedFrame>& frames, SubmittedFrame& frame)
   {
      std::unique_lock lock(mutex);
      changed.wait(lock, [&] { return quits || !frames.empty(); });
      if (frames.empty())
         return false;
      frame = std::move(frames.front());
      frames.pop_front();
      return true;
   }

   // False when it ended, gave up or doesn't answer, which it's told. The driver can take seconds to end the wait for one that is gone.
   bool WaitForHelper(Helper& generator, uint64_t n) const
   {
      constexpr uint32_t STEP_MS = 50;
      bool reached = false;
      for (uint32_t waited = 0; waited < Bridge::MAX_HELPER_WAIT_MS && !reached; waited += STEP_MS)
      {
         reached = Wait(generator.fence_out, n, STEP_MS * MS) == VK_SUCCESS;
         if (!reached && !generator.IsRunning())
            return false;
      }
      uint64_t value = 0;
      if (!reached)
         generator.stuck = true;
      else
         generator.ended = functions.GetSemaphoreCounterValue(dispatch.device, generator.fence_out.handle, &value) != VK_SUCCESS || value == UINT64_MAX;
      return reached && !generator.ended;
   }

   // As long as it takes, as the driver's present would, but the output can go first
   DrawState WaitUntilDrawn(uint64_t n)
   {
      constexpr uint64_t STEP_NS = 50 * MS;
      const double logged_ms = GetTimeMs() + 2000.0;
      bool is_logged = false;
      while (true)
      {
         if (const VkResult result = Wait(rendered, n, STEP_NS); result != VK_TIMEOUT)
            return result == VK_SUCCESS ? DrawState::Drawn : DrawState::Failed;
         if (!is_logged && GetTimeMs() > logged_ms)
         {
            is_logged = true;
            Log::Warning("FG bridge: frame {} isn't drawn after two seconds, it's shown once it is. The game's work on the GPU waits for something.", n);
         }
         const std::scoped_lock lock(mutex);
         if (quits)
            return DrawState::Unfinished;
      }
   }

   // The watcher's thread. The presenter can't take the times itself: its own delays would end up in the pace it follows.
   void Watch()
   {
      Hooks::Scope::Guard scope;
      SetThreadDescription(GetCurrentThread(), L"Luma FG watcher");
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
      SubmittedFrame frame;
      while (Take(submitted_frames, frame))
      {
         // Before the wait for the helper, which only starts once the frame is drawn: its time to answer doesn't include the game's work
         frame.state = WaitUntilDrawn(frame.n);
         if (frame.state == DrawState::Unfinished)
         {
            unfinished_frames.push_back(std::move(frame));
            continue;
         }
         if (frame.generated > 0 && (frame.state != DrawState::Drawn || frame.helper->stuck || frame.helper->ended || !WaitForHelper(*frame.helper, frame.n)))
            frame.generated = 0;
         frame.done_ms = GetTimeMs();
         {
            const std::scoped_lock lock(mutex);
            done_frames.push_back(std::move(frame));
         }
         frame = {};
         changed.notify_all();
      }
   }

   // For copies into the real images. False when the device failed: the one that is acquired isn't presented then.
   bool WaitForCopies(uint64_t value)
   {
      if (Wait(presented, value) == VK_SUCCESS)
         return true;
      has_image = false;
      SetPresentResult(VK_ERROR_DEVICE_LOST);
      return false;
   }

   // Copies into the next real image, long before it's shown, so the present has no GPU work to wait for. `is_generated`: `source` is the helper's, and
   // this is the first copy of it.
   void CopyToSwapchain(VkImage source, bool is_generated)
   {
      Recording& recording = recordings[present_value % RECORDINGS];
      if (!WaitForCopies(recording.value))
         return;
      const VkResult acquired = driver.acquire_next_image(dispatch.device, swapchain, 1000 * MS, recording.acquired, VK_NULL_HANDLE, &real_image);
      copy_start_ms = GetTimeMs(); // After the acquire, which can wait for the display
      has_image = acquired == VK_SUCCESS || acquired == VK_SUBOPTIMAL_KHR;
      if (!has_image)
         return SetPresentResult(acquired);
      const bool from_helper = source != VK_NULL_HANDLE && is_generated;
      VkResult result = Begin(recording.commands) ? VK_SUCCESS : VK_ERROR_OUT_OF_DEVICE_MEMORY;
      if (result == VK_SUCCESS)
      {
         if (from_helper)
            Imports::TakeImages(functions, recording.commands, present_queue.family, {&source, 1});
         constexpr VkImageLayout TARGET = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
         const VkImage target = real_images[real_image];
         const VkImageMemoryBarrier before = MakeBarrier(target, 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_ACCESS_TRANSFER_WRITE_BIT, TARGET);
         const VkImageMemoryBarrier after = MakeBarrier(target, VK_ACCESS_TRANSFER_WRITE_BIT, TARGET, 0, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
         functions.CmdPipelineBarrier(recording.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &before);
         const bool is_own = std::ranges::contains(images, source, &Imports::AllocatedImage::handle);
         constexpr VkImageSubresourceLayers LAYERS = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
         const VkImageCopy region = {.srcSubresource = LAYERS, .dstSubresource = LAYERS, .extent = {extent.width, extent.height, 1}};
         functions.CmdCopyImage(recording.commands, source, is_own ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL, target, TARGET, 1, &region);
         functions.CmdPipelineBarrier(recording.commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &after);
         result = functions.EndCommandBuffer(recording.commands);
      }
      if (result == VK_SUCCESS)
      {
         const uint64_t value = present_value + 1;
         const std::array signals = {copied[real_image], presented.handle};
         const std::array<uint64_t, 2> values = {0, value};
         const VkTimelineSemaphoreSubmitInfo timeline = {
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = uint32_t(values.size()), .pSignalSemaphoreValues = values.data()};
         constexpr VkPipelineStageFlags STAGE = VK_PIPELINE_STAGE_TRANSFER_BIT;
         const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = &timeline,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &recording.acquired,
            .pWaitDstStageMask = &STAGE,
            .commandBufferCount = 1,
            .pCommandBuffers = &recording.commands,
            .signalSemaphoreCount = uint32_t(signals.size()),
            .pSignalSemaphores = signals.data()};
         const std::scoped_lock lock(present_queue.mutex);
         result = functions.QueueSubmit(present_queue.queue, 1, &submit, VK_NULL_HANDLE);
         if (result == VK_SUCCESS)
            recording.value = present_value = value;
      }
      if (result != VK_SUCCESS)
      {
         // The image can't be given back: the game makes another swapchain
         has_image = false;
         SetPresentResult(result == VK_ERROR_DEVICE_LOST ? result : VK_ERROR_OUT_OF_DATE_KHR);
      }
   }

   void ShowImage()
   {
      if (!std::exchange(has_image, false))
         return;
      const VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &copied[real_image],
         .swapchainCount = 1,
         .pSwapchains = &swapchain,
         .pImageIndices = &real_image};
      const std::scoped_lock lock(present_queue.mutex);
      SetPresentResult(driver.queue_present(present_queue.queue, &present));
   }

   // For the game's next calls. An error stays: only another swapchain ends it.
   void SetPresentResult(VkResult result)
   {
      if (result != VK_TIMEOUT && result != VK_NOT_READY && present_result >= VK_SUCCESS)
         present_result = result;
   }

   void ShowFrame(FramePacing& pacing, const SubmittedFrame& frame)
   {
      const uint32_t slot = uint32_t(frame.n % SLOTS);
      const uint32_t generated = pacing.StartFrame(frame.done_ms, frame.generated);
      const auto get_generated = [&](uint32_t i) { return frame.helper->textures[slot][Bridge::GENERATED + i].handle; };
      const VkImage last = generated > 0 && debug_view == DebugView::GeneratedOnly ? get_generated(generated - 1) : images[frame.image].handle;
      CopyToSwapchain(generated > 0 ? get_generated(0) : last, generated > 0);
      WaitForCopies(present_value);
      double target_ms = pacing.GetFirstMs(GetTimeMs() - copy_start_ms);
      for (uint32_t i = 1; i <= generated; i++)
      {
         SleepUntil(target_ms);
         ShowImage();
         CopyToSwapchain(i < generated ? get_generated(i) : last, i < generated);
         const bool is_behind = [this] {
            const std::scoped_lock lock(mutex);
            return !done_frames.empty();
         }();
         target_ms = pacing.GetNextMs(is_behind);
      }
      WaitForCopies(present_value);
      FreeImage(frame.image); // Its copy is what is shown, and a game with two images can need this one before that
      SleepUntil(target_ms);
      ShowImage();
   }

   void FreeImage(uint32_t image)
   {
      {
         const std::scoped_lock lock(mutex);
         free_images.push_back(image);
      }
      changed.notify_all();
   }

   // The presenter's thread
   void Show()
   {
      Hooks::Scope::Guard scope;
      SetThreadDescription(GetCurrentThread(), L"Luma FG presenter");
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
      FramePacing pacing;
      SubmittedFrame frame;
      while (Take(done_frames, frame))
      {
         if (frame.state == DrawState::Drawn)
            ShowFrame(pacing, frame);
         else
         {
            SetPresentResult(VK_ERROR_DEVICE_LOST); // Nothing was acquired for it
            FreeImage(frame.image);
         }
         // Before the frame counts as shown: the game's thread then lets the helper go, and with the last reference here it would end on this thread
         frame.helper.reset();
         {
            const std::scoped_lock lock(mutex);
            shown = frame.n;
            progress_ms = GetTimeMs();
         }
         frame = {};
         changed.notify_all();
      }
   }

   const DeviceDispatch& dispatch;
   const std::shared_ptr<const Hooks::Vulkan::InstanceDispatch> instance;
   const Hooks::Vulkan::DeviceFunctions& functions;
   const Driver& driver;
   const std::shared_ptr<Imports::Owner> owner;
   OwnQueue& present_queue;
   OwnQueue& acquire_queue;
   HWND window = nullptr;
   LUID adapter = {};
   VkExtent2D extent = {};
   VkFormat format = VK_FORMAT_UNDEFINED;
   bool hdr = false;
   std::vector<Imports::AllocatedImage> images; // The game's
   Imports::Semaphore rendered; // A timeline: reaches the frame's number once it's drawn

   // The game's thread
   std::shared_ptr<Helper> helper;
   Tagged tagged; // Set for the present of a frame with its inputs
   std::array<VkCommandPool, SLOTS> input_pools = {};
   std::array<VkCommandBuffer, SLOTS> input_commands = {};
   uint64_t last_generated_frame = 0;
   VkFormat checked_ui_format = VK_FORMAT_UNDEFINED; // What GetSharedUiFormat found for it is the next one
   DXGI_FORMAT shared_ui_format = DXGI_FORMAT_UNKNOWN;
   uint32_t presented_frames = 1;
   bool told_out_of_date = false; // By a present
   float max_nits = 0.f;
   bool failed = false;
   std::string idle_reason;
   std::atomic<DebugView> debug_view = DebugView::Off;

   std::mutex mutex; // Of the next ones
   std::condition_variable changed;
   uint64_t next_frame = 1; // The one being drawn, written by the game's thread only
   std::deque<uint32_t> free_images; // The one freed first comes first: once its copy is made, before that is shown
   std::deque<SubmittedFrame> submitted_frames; // For the watcher
   std::deque<SubmittedFrame> done_frames; // For the presenter
   uint64_t shown = 0;
   double progress_ms = 0.0; // When a frame was shown last, or began to wait for that with none before it
   bool quits = false;

   std::thread watcher, presenter;

   // The presenter's thread
   VkSwapchainKHR swapchain = VK_NULL_HANDLE; // The driver's
   std::vector<VkImage> real_images;
   std::vector<VkSemaphore> copied; // By real image: what its present waits for
   std::array<Recording, RECORDINGS> recordings;
   Imports::Semaphore presented; // A timeline, of `present_value`
   uint64_t present_value = 0;
   double copy_start_ms = 0.0;
   uint32_t real_image = 0;
   bool has_image = false; // `real_image` is acquired, with the next image to show
   std::atomic<VkResult> present_result = VK_SUCCESS; // Which the game gets from its next calls
   std::vector<SubmittedFrame> unfinished_frames; // The watcher's until it ends. With the helper, whose textures the GPU still uses.
   bool is_closed = false;
};

class BridgeProvider final : public Provider
{
public:
   explicit BridgeProvider(Type type)
       : type(type), capabilities{.max_generated_frames = type == Type::DlssG ? Bridge::MAX_GENERATED : 1u, .version = "in Luma-Upscaler.exe"}
   {
   }

   Type GetType() const override { return type; }

   std::optional<LowLatencyType> GetLowLatency() const override { return std::nullopt; }

   const Capabilities& GetCapabilities() const override { return capabilities; }

   std::string GetIdleReason() const override { return output ? output->GetIdleReason() : std::string(); }

   std::string FindStartObstacle(uint32_t vendor_id) const override
   {
      if (System::Modules::IsWine()) // It can't open a D3D fence of another process
         return "it needs Windows in a 32-bit game";
      // Ahead of the GPU: this is what the user can change
      if (!Bridge::HasFiles(type))
         return "Luma-Upscaler.exe or its files are missing";
      return type == Type::DlssG && vendor_id != VENDOR_NVIDIA ? "the GPU or its settings don't support it" : "";
   }

   std::span<const std::string_view> GetRefusedExtensions() const override { return LATER_PRESENTS_REFUSED_EXTENSIONS; }

   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch&) override
   {
      // The first queue presents: on the game's, the shown frames would wait behind its next one. The second tells the game that an image is free, also
      // while a present waits for the display.
      Hooks::Vulkan::DeviceAdditions additions = {
         .extensions = {std::begin(Imports::DEVICE_EXTENSIONS), std::end(Imports::DEVICE_EXTENSIONS)}, .queues = {{.flags = VK_QUEUE_COMPUTE_BIT, .presents = true}, {}}};
      additions.features[size_t(Hooks::Vulkan::UpscalerFeature::TimelineSemaphore)] = true;
      return additions;
   }

   void OnCreateDevice(const DeviceDispatch& created, std::span<const Hooks::Vulkan::AddedQueues> added) override
   {
      dispatch = &created;
      std::ranges::copy(added, added_queues.begin());
      driver = {.create_swapchain = created.create_swapchain,
         .destroy_swapchain = created.destroy_swapchain,
         .get_swapchain_images = created.get_swapchain_images,
         .queue_present = created.queue_present,
         .acquire_next_image = created.acquire_next_image,
         .device_wait_idle = created.device_wait_idle,
         .set_hdr_metadata = created.functions.SetHdrMetadataEXT};
   }

   std::expected<VkSwapchainKHR, std::string> CreateSwapchain(const VkSwapchainCreateInfoKHR& info, HWND window) override
   {
      const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch->physical_device);
      if (!instance || !dispatch->textures)
         return std::unexpected("Luma has no textures on the device");
      const std::expected<LUID, std::string> adapter = Imports::GetAdapter(*instance, *dispatch);
      if (!adapter)
         return std::unexpected(adapter.error());
      present_queue.queue = Hooks::Vulkan::GetQueue(*dispatch, added_queues[0]);
      present_queue.family = added_queues[0].family;
      acquire_queue.queue = Hooks::Vulkan::GetQueue(*dispatch, added_queues[1]);
      acquire_queue.family = added_queues[1].family;
      std::erase_if(closed, [](const std::unique_ptr<Output>& old) { return old->HasEnded(); });
      auto created = std::make_unique<Output>(*dispatch, instance, driver, present_queue, acquire_queue);
      if (std::string error = created->Create(info, window, *adapter); !error.empty())
         return std::unexpected(std::move(error));
      output = std::move(created);
      return output->GetSwapchain();
   }

   void DestroySwapchain() override
   {
      output->Close();
      if (!output->HasEnded())
         closed.push_back(std::move(output));
      output.reset();
   }

   VkImageLayout GetPresentLayout() const override { return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; }

   VkResult GetImages(uint32_t* count, VkImage* images) override { return output->GetImages(count, images); }

   VkResult Acquire(uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) override { return output->Acquire(timeout, semaphore, fence, index); }

   VkResult Present(VkQueue queue, const VkPresentInfoKHR& present) override { return output->Present(queue, present); }

   void SetHdrMetadata(const VkHdrMetadataEXT& metadata) override { output->SetHdrMetadata(metadata); }

   VkResult WaitIdle() override
   {
      output->WaitUntilShown();
      const std::scoped_lock lock(present_queue.mutex, acquire_queue.mutex);
      return Hooks::Vulkan::WaitIdle(*dispatch, driver.device_wait_idle);
   }

   bool BeginFrame(const FrameRequest& frame) override
   {
      const bool generates = output->Tag(type, capabilities, frame);
      rendered_interval_ms = generates ? frame.config.GetRenderedIntervalMs() : 0.0;
      return generates;
   }

   PresentResult EndFrame(uint64_t) override
   {
      PresentResult result = {.frames = output->GetPresentedFrames()};
      result.generating = result.frames > 1;
      return result;
   }

   void StartFrame(uint64_t) override { limiter.Wait(rendered_interval_ms); }

   bool TurnOff() override
   {
      output->Suspend();
      return true;
   }

private:
   Type type; // FSR FG once DLSS-G failed to start with Provider::Auto
   Capabilities capabilities;
   const DeviceDispatch* dispatch = nullptr; // It has the provider
   Driver driver;
   std::array<Hooks::Vulkan::AddedQueues, 2> added_queues;
   OwnQueue present_queue, acquire_queue;
   std::unique_ptr<Output> output;
   std::vector<std::unique_ptr<Output>> closed; // Those the GPU still uses. At the end of the device it's done with them.
   LowLatency::FrameLimiter limiter;
   std::atomic<double> rendered_interval_ms = 0.0; // The limiter's, which can wait on another thread than the presents
};
} // namespace

std::unique_ptr<Provider> CreateBridge(Type type)
{
   return std::make_unique<BridgeProvider>(type);
}
} // namespace Luma::Effects::FG::Vulkan
#endif
