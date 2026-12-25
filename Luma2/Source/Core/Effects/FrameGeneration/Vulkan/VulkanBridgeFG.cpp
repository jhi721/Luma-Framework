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
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Effects/FrameGeneration/FGBridgeProcess.hpp"
#include "Effects/FrameGeneration/FramePacing.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Resources/Vulkan/VulkanImports.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "System/Modules.hpp"
#include "System/MonitorDisplay.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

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
constexpr uint64_t MAX_WAIT_NS = 5000 * MS; // For the game's GPU: longer than Windows lets it hang
constexpr VkImageSubresourceRange WHOLE = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

// The real presents are Luma's, at a time of their own: what a game waits for, times or gives back would be about presents it knows nothing of
constexpr std::array<std::string_view, 7> REFUSED_EXTENSIONS = {VK_KHR_PRESENT_WAIT_EXTENSION_NAME, "VK_KHR_present_wait2", VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME,
   "VK_KHR_swapchain_maintenance1", VK_KHR_SHARED_PRESENTABLE_IMAGE_EXTENSION_NAME, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME, "VK_EXT_present_timing"};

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

// The shared one of an image. Never sRGB: the helper's shaders write them too, and a copy keeps the bits. UNKNOWN for a depth stencil format.
DXGI_FORMAT GetSharedFormat(VkFormat format)
{
   if (Utils::Format::Vulkan::GetAspects(format) != VK_IMAGE_ASPECT_COLOR_BIT)
      return DXGI_FORMAT_UNKNOWN;
   const DXGI_FORMAT shared = Utils::Format::Vulkan::ToDXGI(format);
   switch (shared)
   {
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
   default: return shared;
   }
}

Imports::ImageDesc GetImageDesc(uint32_t format, VkExtent2D extent)
{
   return {.type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT,
      .format = Utils::Format::Vulkan::FromDXGI(DXGI_FORMAT(format)),
      .extent = extent,
      .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
}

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

   ~Helper()
   {
      End();
      if (message)
         CloseHandles();
      Stop();
   }

   Imports::ImageDesc GetDesc(uint32_t texture) const
   {
      if (texture == Bridge::DEPTH)
         return GetImageDesc(message->depth_format, {message->input_width, message->input_height});
      if (texture == Bridge::MOTION_VECTORS)
         return GetImageDesc(message->motion_vectors_format, {message->motion_vectors_width, message->motion_vectors_height});
      if (texture == Bridge::UI)
         return GetImageDesc(message->ui_format, {message->width, message->height});
      return GetImageDesc(message->format, {message->width, message->height});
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
   // Those it gave this process and nothing imported
   void CloseHandles()
   {
      for (auto& slot : message->textures)
         for (uint64_t& texture : slot)
            Imports::TakeHandle(texture);
      Imports::TakeHandle(message->fence_in);
      Imports::TakeHandle(message->fence_out);
   }
};

struct SubmittedFrame
{
   uint64_t n = 0;
   uint32_t image = 0;
   uint32_t generated = 0;
   std::shared_ptr<Helper> helper; // Null without generated frames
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
   Output(const DeviceDispatch& dispatch, const Driver& driver, OwnQueue& present_queue, OwnQueue& acquire_queue)
       : dispatch(dispatch), functions(dispatch.functions), driver(driver), owner(Resources::Database::Vulkan::GetOwner(dispatch)), present_queue(present_queue), acquire_queue(acquire_queue)
   {
   }

   ~Output()
   {
      StopHelper();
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
      for (const VkCommandPool pool : input_pools)
         functions.DestroyCommandPool(dispatch.device, pool, nullptr);
      driver.destroy_swapchain(dispatch.device, swapchain, nullptr);
      for (const VkSemaphore semaphore : copied)
         functions.DestroySemaphore(dispatch.device, semaphore, nullptr);
   }

   Output(const Output&) = delete;
   Output& operator=(const Output&) = delete;

   // The error, empty when it's there
   std::string Create(const VkSwapchainCreateInfoKHR& info, HWND game_window, const LUID& game_adapter)
   {
      const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
      VkSurfaceCapabilitiesKHR surface = {};
      VkBool32 can_present = VK_FALSE;
      if (!instance || !instance->get_physical_device_surface_capabilities || !instance->get_physical_device_surface_support ||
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
      if (!Imports::CanImport(*instance, dispatch.physical_device, GetImageDesc(GetSharedFormat(format), extent)))
         return std::format("the device can't share its images of {}x{} with the 64 bit helper (VkFormat {})", extent.width, extent.height, int32_t(format));

      // The game's own, one more than it's ahead by. Before the swapchain, which retires the old one even when this fails.
      const std::array families = {dispatch.graphics_queue_family, present_queue.family};
      const bool is_shared = families[0] != families[1]; // With one of its own the count isn't read, but it keeps the allocator's families out
      for (uint32_t i = 0; i < std::max(info.minImageCount, SLOTS); i++)
      {
         auto image = Resources::Allocator::Vulkan::Allocate(owner,
            {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
               .imageType = VK_IMAGE_TYPE_2D,
               .format = format,
               .extent = {extent.width, extent.height, 1},
               .mipLevels = 1,
               .arrayLayers = 1,
               .samples = VK_SAMPLE_COUNT_1_BIT,
               .tiling = VK_IMAGE_TILING_OPTIMAL,
               .usage = info.imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               .sharingMode = is_shared ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
               .queueFamilyIndexCount = is_shared ? 2u : 1u,
               .pQueueFamilyIndices = families.data()});
         if (!image)
            return std::format("its images couldn't be made ({}, {})", image.error().step, int32_t(image.error().result));
         images.push_back(std::move(*image));
         free_images.push_back(i);
      }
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

   VkResult GetImages(uint32_t* count, VkImage* result) const
   {
      const uint32_t given = result ? std::min(*count, uint32_t(images.size())) : uint32_t(images.size());
      for (uint32_t i = 0; result && i < given; i++)
         result[i] = images[i].handle;
      *count = given;
      return given < images.size() ? VK_INCOMPLETE : VK_SUCCESS;
   }

   // The image that was shown first, once it was
   VkResult Acquire(uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index)
   {
      // Found between two calls of the game, a resize is the present's to tell first: some games take it only from there, and others only from here
      if (const VkResult result = present_result; result < VK_SUCCESS && (result != VK_ERROR_OUT_OF_DATE_KHR || told_out_of_date))
         return result;
      constexpr uint64_t LONGEST_NS = 3'600'000 * MS;
      {
         std::unique_lock lock(mutex);
         if (!changed.wait_for(lock, std::chrono::nanoseconds(std::min(timeout, LONGEST_NS)), [this] { return !free_images.empty() && HasFreeSlot(); }))
            return timeout == 0 ? VK_NOT_READY : VK_TIMEOUT;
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
            StopHelper();
            failed = false; // Turning it on again is another try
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
      {
         std::unique_lock lock(mutex);
         changed.wait_for(lock, std::chrono::nanoseconds(MAX_WAIT_NS), [this] { return HasFreeSlot(); });
      }
      SubmittedFrame frame = {.n = next_frame, .image = present.pImageIndices[0], .helper = std::move(tagged.helper)};
      tagged.helper.reset();
      const uint32_t slot = uint32_t(frame.n % SLOTS);
      const bool has_hudless = frame.helper && HasHudless(*tagged.inputs);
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

   bool Begin(VkCommandPool pool, VkCommandBuffer commands) const
   {
      const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      return functions.ResetCommandPool(dispatch.device, pool, 0) == VK_SUCCESS && functions.BeginCommandBuffer(commands, &begin) == VK_SUCCESS;
   }

   bool Wait(const Imports::Semaphore& semaphore, uint64_t value, uint64_t timeout = MAX_WAIT_NS) const
   {
      const VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &semaphore.handle, .pValues = &value};
      return functions.WaitSemaphores(dispatch.device, &wait, timeout) == VK_SUCCESS;
   }

   // With the mutex: the frame being drawn has the textures and commands of one that was shown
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
      const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
      for (const Image* const input : {&inputs.depth, &inputs.motion_vectors})
      {
         const VkExtent2D size = {input->extent.width, input->extent.height};
         if (!instance || !Imports::CanImport(*instance, dispatch.physical_device, GetImageDesc(GetSharedFormat(input->format), size)))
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
      idle_reason = "Luma-Upscaler.exe is starting";
      Log::Info("FG bridge: started the helper for {}, {}x{}, {} generated per rendered frame", GetTypeName(type), extent.width, extent.height, wanted.generated_frames);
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

   bool HasHudless(const FrameInputs& inputs) const
   {
      return inputs.hudless && inputs.hudless.extent.width == extent.width && inputs.hudless.extent.height == extent.height && inputs.hudless.format == format;
   }

   // Unknown for a UI that DLSS-G or the helper can't use
   DXGI_FORMAT GetSharedUiFormat(const FrameInputs& inputs)
   {
      const Image& ui = inputs.ui;
      if (!HasHudless(inputs) || !ui || ui.extent.width != extent.width || ui.extent.height != extent.height || !(ui.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || !GetOptions().ui_premultiplied_alpha)
         return DXGI_FORMAT_UNKNOWN;
      if (ui.format != checked_ui_format)
      {
         checked_ui_format = ui.format;
         shared_ui_format = GetSharedFormat(ui.format);
         const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
         if (shared_ui_format == DXGI_FORMAT_R10G10B10A2_UNORM || !instance || !Imports::CanImport(*instance, dispatch.physical_device, GetImageDesc(shared_ui_format, extent)))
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
      if (!Begin(input_pools[slot], commands))
         return false;
      std::vector<VkImage> shared;
      for (const Imports::AllocatedImage& texture : generator.textures[slot])
         if (texture.handle)
            shared.push_back(texture.handle);
      // What they had was shown
      Imports::BeginImages(functions, commands, shared);

      constexpr VkImageLayout SOURCE = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, REST = Resources::Allocator::Vulkan::REST_LAYOUT;

      struct Source
      {
         Bridge::Texture texture;
         VkImage image;
         VkExtent2D extent;
      };

      // The frame is in the layout of GetPresentLayout
      std::vector<Source> sources = {{Bridge::FRAME, images[image].handle, extent},
         {Bridge::DEPTH, inputs.depth.image, {inputs.depth.extent.width, inputs.depth.extent.height}},
         {Bridge::MOTION_VECTORS, inputs.motion_vectors.image, {inputs.motion_vectors.extent.width, inputs.motion_vectors.extent.height}}};
      if (has_hudless)
         sources.push_back({Bridge::HUDLESS, inputs.hudless.image, extent});
      if (has_ui)
         sources.push_back({Bridge::UI, inputs.ui.image, extent});
      std::vector<VkImageMemoryBarrier> barriers;
      for (const Source& source : sources)
         barriers.push_back(MakeBarrier(source.image, VK_ACCESS_MEMORY_WRITE_BIT, source.texture == Bridge::FRAME ? SOURCE : REST, VK_ACCESS_TRANSFER_READ_BIT, SOURCE));
      functions.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
      for (const Source& source : sources)
         CopyImage(commands, source.image, SOURCE, generator.textures[slot][source.texture].handle, VK_IMAGE_LAYOUT_GENERAL, source.extent);
      for (VkImageMemoryBarrier& barrier : barriers)
      {
         std::swap(barrier.oldLayout, barrier.newLayout);
         barrier.srcAccessMask = 0;
         barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      }
      functions.CmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
      Imports::GiveImages(functions, commands, dispatch.graphics_queue_family, shared);
      return functions.EndCommandBuffer(commands) == VK_SUCCESS;
   }

   void CopyImage(VkCommandBuffer commands, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, VkExtent2D size) const
   {
      constexpr VkImageSubresourceLayers LAYERS = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      const VkImageCopy region = {.srcSubresource = LAYERS, .dstSubresource = LAYERS, .extent = {size.width, size.height, 1}};
      functions.CmdCopyImage(commands, source, source_layout, target, target_layout, 1, &region);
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
         reached = Wait(generator.fence_out, n, STEP_MS * MS);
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

   // The watcher's thread. The presenter can't take the times itself: its own delays would end up in the pace it follows.
   void Watch()
   {
      Hooks::Scope::Guard scope;
      SetThreadDescription(GetCurrentThread(), L"Luma FG watcher");
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
      SubmittedFrame frame;
      while (Take(submitted_frames, frame))
      {
         if (frame.generated > 0 && (frame.helper->stuck || frame.helper->ended || !WaitForHelper(*frame.helper, frame.n)))
            frame.generated = 0;
         Wait(rendered, frame.n);
         frame.done_ms = GetTimeMs();
         {
            const std::scoped_lock lock(mutex);
            done_frames.push_back(std::move(frame));
         }
         frame = {};
         changed.notify_all();
      }
   }

   // Copies into the next real image, long before it's shown, so the present has no GPU work to wait for. `is_generated`: it's the helper's, and
   // the first copy of it.
   void CopyToSwapchain(VkImage source, bool is_generated)
   {
      Recording& recording = recordings[present_value % RECORDINGS];
      Wait(presented, recording.value);
      const VkResult acquired = driver.acquire_next_image(dispatch.device, swapchain, 1000 * MS, recording.acquired, VK_NULL_HANDLE, &real_image);
      copy_start_ms = GetTimeMs(); // Without what the display takes
      has_image = acquired == VK_SUCCESS || acquired == VK_SUBOPTIMAL_KHR;
      if (!has_image)
         return SetPresentResult(acquired);
      const bool from_helper = source != VK_NULL_HANDLE && is_generated;
      VkResult result = Begin(recording.pool, recording.commands) ? VK_SUCCESS : VK_ERROR_OUT_OF_DEVICE_MEMORY;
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
         CopyImage(recording.commands, source, is_own ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL, target, TARGET, extent);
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
         const uint32_t slot = uint32_t(frame.n % SLOTS);
         const uint32_t generated = pacing.StartFrame(frame.done_ms, frame.generated);
         const auto get_generated = [&](uint32_t i) { return frame.helper->textures[slot][Bridge::GENERATED + i].handle; };
         const VkImage last = generated > 0 && debug_view == DebugView::GeneratedOnly ? get_generated(generated - 1) : images[frame.image].handle;
         CopyToSwapchain(generated > 0 ? get_generated(0) : last, generated > 0);
         Wait(presented, present_value);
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
         SleepUntil(target_ms);
         ShowImage();
         Wait(presented, present_value); // The game draws into the image again
         {
            const std::scoped_lock lock(mutex);
            shown = frame.n;
            free_images.push_back(frame.image);
         }
         frame = {};
         changed.notify_all();
      }
   }

   const DeviceDispatch& dispatch;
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
   std::deque<uint32_t> free_images; // The first one shown first
   std::deque<SubmittedFrame> submitted_frames; // For the watcher
   std::deque<SubmittedFrame> done_frames; // For the presenter
   uint64_t shown = 0;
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

   std::span<const std::string_view> GetRefusedExtensions(const Hooks::Vulkan::InstanceDispatch& instance) const override { return GetObstacle(instance) ? std::span<const std::string_view>() : REFUSED_EXTENSIONS; }

   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch& instance) override
   {
      if (const char* const obstacle = GetObstacle(instance))
         return std::unexpected(obstacle);
      // One presents, or the shown frames would wait behind the game's next one. The other tells the game that an image is free, also while a
      // present waits for the display.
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
      GetQueue(present_queue, added_queues[0]);
      GetQueue(acquire_queue, added_queues[1]);
      auto created = std::make_unique<Output>(*dispatch, driver, present_queue, acquire_queue);
      if (std::string error = created->Create(info, window, *adapter); !error.empty())
         return std::unexpected(std::move(error));
      output = std::move(created);
      return output->GetSwapchain();
   }

   void DestroySwapchain() override { output.reset(); }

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
      limiter.Wait(rendered_interval_ms);
      return result;
   }

   bool TurnOff() override
   {
      output->Suspend();
      return true;
   }

private:
   // Why the helper can't start, whatever the device has
   const char* GetObstacle(const Hooks::Vulkan::InstanceDispatch& instance) const
   {
      if (instance.is_dxvk) // A present of Luma's doesn't return from NVIDIA's driver (610.88), in most starts. The cause isn't found.
         return "it doesn't work on DXVK in a 32-bit game yet";
      if (System::Modules::IsWine()) // It can't open a D3D fence of another process
         return "it needs Windows in a 32-bit game";
      return Bridge::HasFiles(type) ? nullptr : "Luma-Upscaler.exe or its files are missing";
   }

   void GetQueue(OwnQueue& own, const Hooks::Vulkan::AddedQueues& added) const
   {
      own.family = added.family;
      dispatch->get_device_queue(dispatch->device, added.family, added.first, &own.queue);
      Hooks::Vulkan::RecordDeviceQueue(dispatch->device, added.family, own.queue);
   }

   Type type; // FSR FG once DLSS-G failed to start with Provider::Auto
   Capabilities capabilities;
   const DeviceDispatch* dispatch = nullptr; // It has the provider
   Driver driver;
   std::array<Hooks::Vulkan::AddedQueues, 2> added_queues;
   OwnQueue present_queue, acquire_queue;
   std::unique_ptr<Output> output;
   LowLatency::FrameLimiter limiter;
   double rendered_interval_ms = 0.0; // The limiter's, from BeginFrame to EndFrame
};
} // namespace

std::unique_ptr<Provider> CreateBridge(Type type)
{
   return std::make_unique<BridgeProvider>(type);
}
} // namespace Luma::Effects::FG::Vulkan
#endif
