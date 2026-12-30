#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"

#if LUMA_USE_NVAPI
// Before nvapi.h, which leaves out the functions of the APIs not included yet
#include <d3d11.h>
#include <d3d12.h>
#include <nvapi.h>
#endif

#include "Log/Log.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <string_view>
#include <vector>

#include "Compatibility/CompatibilityModule.hpp"
#include "Effects/FrameGeneration/DlssG.hpp"
#include "Effects/FrameGeneration/Reflex.hpp"
#include "Effects/FrameGeneration/StreamlineRuntime.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxSession.hpp"
#endif

namespace Luma {
namespace Effects {
namespace FG {
namespace Vulkan {
namespace {
bool HasNvidiaGpu()
{
#if LUMA_USE_NVAPI
   static const bool LOADED = NvAPI_Initialize() == NVAPI_OK;
   return LOADED;
#else
   return true;
#endif
}
} // namespace

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
namespace {
// Streamline takes one device for the process. Only compared.
std::atomic<VkDevice> bound_device = VK_NULL_HANDLE;

constexpr const char* UNSUPPORTED = "the GPU or its settings don't support it";
constexpr const char* RAN_BEFORE = "Streamline ran on another Vulkan device: restart the game";

// Streamline looks for the GPU in the dxgi.dll of the process, and DXVK's tells games that an NVIDIA GPU is AMD's (dxgi.hideNvidiaGpu) unless it's told
// not to. By its version's resource, which names it: a version.dll of another's can be in the process.
bool HasDxvkDxgi()
{
   const HMODULE module = GetModuleHandleW(L"dxgi.dll");
   const HRSRC resource = module ? FindResourceW(module, MAKEINTRESOURCEW(VS_VERSION_INFO), RT_VERSION) : nullptr;
   const HGLOBAL loaded = resource ? LoadResource(module, resource) : nullptr;
   return loaded && std::wstring_view(static_cast<const wchar_t*>(LockResource(loaded)), SizeofResource(module, resource) / sizeof(wchar_t)).contains(L"DXVK");
}

constexpr const wchar_t* SHOW_NVIDIA = L"DXVK_ENABLE_NVAPI";
std::atomic<bool> shows_nvidia = false; // Set by Luma

// DXVK reads it for the default of dxgi.hideNvidiaGpu when a factory is made. False when it's set already, or DXVK isn't there.
bool ShowNvidia()
{
   if (!HasDxvkDxgi() || GetEnvironmentVariableW(SHOW_NVIDIA, nullptr, 0) != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND || !SetEnvironmentVariableW(SHOW_NVIDIA, L"1"))
      return false;
   shows_nvidia = true;
   return true;
}

struct NvidiaShown
{
   explicit NvidiaShown(bool wanted) : shown(wanted && ShowNvidia()) {}

   ~NvidiaShown()
   {
      if (shown)
         RestoreDxvk();
   }

   NvidiaShown(const NvidiaShown&) = delete;
   NvidiaShown& operator=(const NvidiaShown&) = delete;

   const bool shown;
};

class DlssGProvider final : public Provider
{
public:
   ~DlssGProvider() override
   {
      if (!is_bound)
         return;
      Reflex::Unload(reflex);
      const auto lock = SR::Vulkan::NgxSession::LockCalls();
      // Super resolution's DLSS is gone from this device
      if (SR::Vulkan::NgxSession::RemoveUser(device))
         Streamline::Shutdown();
   }

   Type GetType() const override { return Type::DlssG; }

   std::optional<LowLatencyType> GetLowLatency() const override { return LowLatencyType::Reflex; }

   const Capabilities& GetCapabilities() const override { return state.capabilities; }

   std::string FindStartObstacle(uint32_t vendor_id) const override
   {
      if (vendor_id != VENDOR_NVIDIA)
         return UNSUPPORTED;
      const std::string missing = FindMissingLibrary(L"Streamline", L"sl.interposer.dll", L"Streamline");
      return missing.empty() ? missing : "Streamline didn't start, " + missing;
   }

   std::span<const std::string_view> GetRefusedExtensions() const override { return LATER_PRESENTS_REFUSED_EXTENSIONS; }

   std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice physical_device_, const Hooks::Vulkan::InstanceDispatch& instance_dispatch) override
   {
      if (bound_device.load())
         return std::unexpected(RAN_BEFORE);
      if (Compatibility::HasGameStreamline())
         return std::unexpected("the game runs Streamline itself");
      if (!instance_dispatch.get_physical_device_surface_present_modes)
         return std::unexpected("the instance can't list its surfaces' present modes");
      const auto lock = SR::Vulkan::NgxSession::LockCalls();
      if (!Streamline::Initialize(sl::RenderAPI::eVulkan))
         return std::unexpected("Streamline didn't start");
      sl::AdapterInfo adapter;
      adapter.vkPhysicalDevice = physical_device_;
      if (const sl::Result support = Streamline::GetAdapterSupport(adapter); support != sl::Result::eOk)
      {
         const bool is_hidden = support == sl::Result::eErrorNoSupportedAdapterFound && HasDxvkDxgi() && HasNvidiaGpu();
         if (is_hidden && GetProvider() == FG::Provider::DlssG && !instance_dispatch.asked_for_nvidia)
            return std::unexpected(PICKED_LATER);
         return std::unexpected(is_hidden ? "DXVK hides the NVIDIA GPU from Streamline (dxgi.hideNvidiaGpu)" : UNSUPPORTED);
      }
      physical_device = physical_device_;
      asked_for_nvidia = instance_dispatch.asked_for_nvidia;
      get_present_modes = instance_dispatch.get_physical_device_surface_present_modes;

      // Without its own optical flow queue: DLSS-G then runs it through its interop. The features are the ones it names.
      using Hooks::Vulkan::UpscalerFeature;
      Hooks::Vulkan::DeviceAdditions additions = {.queues = {{.flags = VK_QUEUE_GRAPHICS_BIT, .count = 1}, {.flags = VK_QUEUE_COMPUTE_BIT, .count = 1}}};
      for (const UpscalerFeature feature :
         {UpscalerFeature::TimelineSemaphore, UpscalerFeature::DescriptorIndexing, UpscalerFeature::BufferDeviceAddress, UpscalerFeature::Synchronization2,
            UpscalerFeature::PrivateData}) // Streamline doesn't name the last one
         additions.features[size_t(feature)] = true;
      for (const sl::Feature feature : {sl::kFeatureDLSS_G, sl::kFeatureReflex})
      {
         sl::FeatureRequirements requirements;
         if (const sl::Result result = Streamline::GetApi().get_requirements(feature, requirements); result != sl::Result::eOk)
            return std::unexpected(std::format("slGetFeatureRequirements failed ({})", int(result)));
         additions.extensions.insert(additions.extensions.end(), requirements.vkDeviceExtensions, requirements.vkDeviceExtensions + requirements.vkNumDeviceExtensions);
         additions.queues[0].count = std::max(additions.queues[0].count, requirements.vkNumGraphicsQueuesRequired);
         additions.queues[1].count = std::max(additions.queues[1].count, requirements.vkNumComputeQueuesRequired);
      }
      return additions;
   }

   void OnCreateDevice(const DeviceDispatch& dispatch, std::span<const Hooks::Vulkan::AddedQueues> queues_) override
   {
      device = dispatch.device;
      instance = dispatch.instance;
      set_hdr_metadata = dispatch.functions.SetHdrMetadataEXT;
      queues.assign(queues_.begin(), queues_.end());
   }

   std::expected<VkSwapchainKHR, std::string> CreateSwapchain(const VkSwapchainCreateInfoKHR& info, HWND window_) override
   {
      if (const std::string error = Bind(); !error.empty())
         return std::unexpected(error);
      // Streamline knows the windows of the surfaces it made only
      const VkWin32SurfaceCreateInfoKHR surface_info = {
         .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, .hinstance = GetModuleHandleW(nullptr), .hwnd = window_};
      if (const VkResult result = functions.create_surface(instance, &surface_info, nullptr, &surface); result != VK_SUCCESS)
         return std::unexpected(std::format("vkCreateWin32SurfaceKHR failed ({})", int32_t(result)));
      VkSwapchainCreateInfoKHR used = info;
      used.surface = surface;
      used.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; // It copies its frames to them
      used.presentMode = GetPresentMode(info);
      VkSwapchainKHR created = VK_NULL_HANDLE;
      const NvidiaShown shown(asked_for_nvidia); // NVIDIA's driver presents through D3D12 and makes factories of DXVK's for it. DXVK 2.x reads for each.
      if (const VkResult result = functions.create_swapchain(device, &used, nullptr, &created); result != VK_SUCCESS)
      {
         functions.destroy_surface(instance, std::exchange(surface, VkSurfaceKHR(VK_NULL_HANDLE)), nullptr);
         return std::unexpected(std::format("vkCreateSwapchainKHR failed ({})", int32_t(result)));
      }
      Streamline::IgnoreModules();
      swapchain = created;
      window = window_;
      extent = info.imageExtent;
      state.reset = true;
      // Both are the swapchain's
      state.applied_enabled.reset();
      reflex.applied_mode.reset();
      DlssG::UpdateCapabilities(state);
      return created;
   }

   void DestroySwapchain() override
   {
      functions.destroy_swapchain(device, swapchain, nullptr);
      swapchain = VK_NULL_HANDLE;
      functions.destroy_surface(instance, std::exchange(surface, VkSurfaceKHR(VK_NULL_HANDLE)), nullptr);
   }

   VkResult GetImages(uint32_t* count, VkImage* images) override { return functions.get_swapchain_images(device, swapchain, count, images); }

   VkResult Acquire(uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) override
   {
      return functions.acquire_next_image(device, swapchain, timeout, semaphore, fence, index);
   }

   VkResult Present(VkQueue queue, const VkPresentInfoKHR& present) override { return functions.queue_present(queue, &present); }

   void SetHdrMetadata(const VkHdrMetadataEXT& metadata) override
   {
      if (set_hdr_metadata)
         set_hdr_metadata(device, 1, &swapchain, &metadata);
   }

   VkResult WaitIdle() override { return functions.device_wait_idle(device); }

   bool BeginFrame(const FrameRequest& frame) override
   {
      std::unique_lock lock(start_mutex, std::defer_lock);
      if (reflex.applied_mode != frame.low_latency)
         lock.lock(); // Streamline doesn't take a new mode on one thread while another sleeps
      const bool reflex_failed = !Reflex::SetMode(reflex, frame.low_latency);
      if (lock)
         lock.unlock();
      sleeps = reflex.applied_mode.value_or(LowLatencyMode::Off) != LowLatencyMode::Off;
      Config config = frame.config;
      config.generate = TagFrame(frame.config.generate && !reflex_failed ? frame.inputs : FrameInputs{}, frame.frame_id);
      // The coordinator's reason goes before a tagging error or a latency failure
      if (frame.idle_reason)
         state.idle_reason = frame.idle_reason;
      else if (reflex_failed)
         state.idle_reason = "Reflex couldn't be turned on";
      config = DlssG::ConfigureFrame(state, config);
      rendered_interval_ms = config.GetRenderedIntervalMs();
      Reflex::MarkPresentStart(reflex, frame.frame_id);
      return config.generate;
   }

   PresentResult EndFrame(uint64_t frame_id) override
   {
      Reflex::MarkPresentEnd(reflex, frame_id);
      const std::optional<DlssG::PresentStatus> status = DlssG::GetPresentStatus(state);
      DlssG::LogGenerating(state, status, window);
      // Streamline also pauses when the window loses focus
      PresentResult result = {.generating = status && status->frames > 1 && status->status == 0, .knows_read = status.has_value()};
      if (status)
      {
         result.frames = std::max(1u, status->frames);
         result.sdk_frames = status->frames;
         result.sdk_status = status->status;
         if (status->inputs_value != 0)
         {
            result.inputs_ready = VkSemaphore(status->inputs_ready);
            result.inputs_value = status->inputs_value;
         }
      }
      return result;
   }

   void StartFrame(uint64_t frame_id) override
   {
      const std::scoped_lock lock(start_mutex);
      // Not Reflex's own limit, which another tool (Display Commander) can replace
      limiter.Wait(rendered_interval_ms);
      starting.applied_mode = sleeps ? LowLatencyMode::On : LowLatencyMode::Off;
      Reflex::Sleep(starting, frame_id);
#if DEVELOPMENT
      constexpr uint32_t REPORT_INTERVAL = 30;
      if (starts++ % REPORT_INTERVAL == 0)
         latency_ms = Reflex::GetLatencyMs(starting);
#endif
   }

   double GetLatencyMs() const override { return latency_ms; }

   bool TurnOff() override
   {
      state.reset = true;
      return DlssG::TurnOff(state);
   }

private:
   // Streamline's own, over the driver's
   struct Functions
   {
      PFN_vkCreateWin32SurfaceKHR create_surface = nullptr;
      PFN_vkDestroySurfaceKHR destroy_surface = nullptr;
      PFN_vkCreateSwapchainKHR create_swapchain = nullptr;
      PFN_vkDestroySwapchainKHR destroy_swapchain = nullptr;
      PFN_vkGetSwapchainImagesKHR get_swapchain_images = nullptr;
      PFN_vkAcquireNextImageKHR acquire_next_image = nullptr;
      PFN_vkQueuePresentKHR queue_present = nullptr;
      PFN_vkDeviceWaitIdle device_wait_idle = nullptr;
   };

   // At the first swapchain: a game can make devices it never presents with. The error, empty when it's done.
   std::string Bind()
   {
      if (is_bound)
         return bind_error;
      const auto lock = SR::Vulkan::NgxSession::LockCalls();
      VkDevice expected = VK_NULL_HANDLE;
      if (!bound_device.compare_exchange_strong(expected, device))
         return RAN_BEFORE;
      if (!SR::Vulkan::NgxSession::AddUser(device))
      {
         bound_device = VK_NULL_HANDLE; // Streamline doesn't have it
         return "NGX still has a destroyed device's objects: restart the game";
      }
      is_bound = true;
      bind_error = StartStreamline();
      return bind_error;
   }

   // Once: Streamline takes a device only once, so a second try would only hide the first one's error
   std::string StartStreamline()
   {
      SR::Vulkan::NgxSession::SetStarted(device); // Streamline starts it, and doesn't say when
      sl::VulkanInfo info;
      info.device = device;
      info.instance = instance;
      info.physicalDevice = physical_device;
      info.graphicsQueueFamily = queues[0].family;
      info.graphicsQueueIndex = queues[0].first;
      info.computeQueueFamily = queues[1].family;
      info.computeQueueIndex = queues[1].first;
      if (const sl::Result result = Streamline::GetApi().set_vulkan_info(info); result != sl::Result::eOk)
         return std::format("slSetVulkanInfo failed ({})", int(result));
      Streamline::IgnoreModules();
      const auto get_instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(Streamline::GetInterposer(), "vkGetInstanceProcAddr"));
      const auto get_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(Streamline::GetInterposer(), "vkGetDeviceProcAddr"));
      Functions found;
      if (get_instance_proc)
      {
         found.create_surface = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(get_instance_proc(instance, "vkCreateWin32SurfaceKHR"));
         found.destroy_surface = reinterpret_cast<PFN_vkDestroySurfaceKHR>(get_instance_proc(instance, "vkDestroySurfaceKHR"));
      }
      const auto find = [&]<typename T>(T& target, const char* name) {
         target = get_proc ? reinterpret_cast<T>(get_proc(device, name)) : nullptr;
         return target != nullptr;
      };
      if (!found.create_surface || !found.destroy_surface || !find(found.create_swapchain, "vkCreateSwapchainKHR") || !find(found.destroy_swapchain, "vkDestroySwapchainKHR") ||
         !find(found.get_swapchain_images, "vkGetSwapchainImagesKHR") || !find(found.acquire_next_image, "vkAcquireNextImageKHR") ||
         !find(found.queue_present, "vkQueuePresentKHR") || !find(found.device_wait_idle, "vkDeviceWaitIdle"))
         return "Streamline misses a function of the swapchain's";
      if (!DlssG::Load(state))
         return "Streamline has no DLSS-G functions";
      state.keeps_queue_free = true;
      if (!Reflex::Load(reflex, true))
         return "Reflex isn't available";
      starting = reflex;
      functions = found;
      return {};
   }

   // DLSS-G has no VSync on Vulkan: it paces the frames by itself, and FIFO would queue them up
   VkPresentModeKHR GetPresentMode(const VkSwapchainCreateInfoKHR& info) const
   {
      if (info.presentMode != VK_PRESENT_MODE_FIFO_KHR && info.presentMode != VK_PRESENT_MODE_FIFO_RELAXED_KHR)
         return info.presentMode;
      uint32_t count = 0;
      get_present_modes(physical_device, info.surface, &count, nullptr);
      std::vector<VkPresentModeKHR> modes(count);
      get_present_modes(physical_device, info.surface, &count, modes.data());
      for (const VkPresentModeKHR mode : {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR})
      {
         if (std::ranges::contains(modes, mode))
         {
            Log::Info("FG DLSS-G: the game's VSync is off, it isn't supported on Vulkan (present mode {} instead of {})", int(mode), int(info.presentMode));
            return mode;
         }
      }
      return info.presentMode;
   }

   bool TagFrame(const FrameInputs& inputs, uint64_t frame_id)
   {
      const sl::FrameToken* const token = Reflex::GetFrameToken(reflex, frame_id);
      if (!token)
      {
         state.idle_reason = "no Streamline frame token";
         return false;
      }
      const FrameConstants& frame = inputs.constants;
      const bool valid = DlssG::SetConstants(state, *token, frame, inputs.depth && inputs.motion_vectors, {extent.width, extent.height});
      const bool use_ui = inputs.hudless && inputs.ui && inputs.ui.extent.width == extent.width && inputs.ui.extent.height == extent.height && GetOptions().ui_premultiplied_alpha &&
         inputs.ui.format != VK_FORMAT_A2B10G10R10_UNORM_PACK32 && inputs.ui.format != VK_FORMAT_A2R10G10B10_UNORM_PACK32;
      constexpr auto MAKE_RESOURCE = [](const Image& image) {
         sl::Resource resource{sl::ResourceType::eTex2d, reinterpret_cast<void*>(image.image), nullptr, reinterpret_cast<void*>(image.view), uint32_t(image.layout)};
         resource.width = image.extent.width;
         resource.height = image.extent.height;
         resource.nativeFormat = uint32_t(image.format);
         resource.mipLevels = 1;
         resource.arrayLayers = 1;
         resource.flags = 0;
         resource.usage = image.usage;
         return resource;
      };
      const auto get_extent = [&](const Image& image) {
         return sl::Extent{0, 0, std::min(image.extent.width, frame.render_size.x), std::min(image.extent.height, frame.render_size.y)};
      };
      const sl::Extent depth_extent = get_extent(inputs.depth), motion_extent = get_extent(inputs.motion_vectors), output_extent{0, 0, extent.width, extent.height};
      sl::Resource depth = MAKE_RESOURCE(inputs.depth), motion = MAKE_RESOURCE(inputs.motion_vectors), hudless = MAKE_RESOURCE(inputs.hudless), ui = MAKE_RESOURCE(inputs.ui);
      constexpr auto UNTIL_PRESENT = sl::ResourceLifecycle::eValidUntilPresent;
      const sl::ResourceTag tags[] = {
         {valid ? &depth : nullptr, sl::kBufferTypeDepth, UNTIL_PRESENT, &depth_extent},
         {valid ? &motion : nullptr, sl::kBufferTypeMotionVectors, UNTIL_PRESENT, &motion_extent},
         {valid && inputs.hudless ? &hudless : nullptr, sl::kBufferTypeHUDLessColor, UNTIL_PRESENT, &output_extent},
         {valid && use_ui ? &ui : nullptr, sl::kBufferTypeUIColorAndAlpha, UNTIL_PRESENT, &output_extent},
      };
      if (valid)
         state.recompose_ui = use_ui;
      return DlssG::SetTags(state, *token, tags, nullptr, valid);
   }

   DlssG::State state;
   Reflex::State reflex;
   std::atomic<double> rendered_interval_ms = 0.0; // The limiter's
   std::atomic<bool> sleeps = false; // Reflex is on
   std::atomic<double> latency_ms = 0.0; // Development, read where nothing sleeps

   // ---- StartFrame's, which can be on another thread than the presents ----
   std::mutex start_mutex; // Held while it waits: the presents only take it for a new mode
   Reflex::State starting; // Its own tokens
   uint32_t starts = 0;
   LowLatency::FrameLimiter limiter;

   VkInstance instance = VK_NULL_HANDLE;
   VkPhysicalDevice physical_device = VK_NULL_HANDLE;
   VkDevice device = VK_NULL_HANDLE;
   PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_present_modes = nullptr;
   PFN_vkSetHdrMetadataEXT set_hdr_metadata = nullptr;
   std::vector<Hooks::Vulkan::AddedQueues> queues; // Graphics, compute
   Functions functions;
   bool asked_for_nvidia = false; // InstanceDispatch's
   bool is_bound = false; // Streamline has this device
   std::string bind_error; // Then

   VkSurfaceKHR surface = VK_NULL_HANDLE; // A second one of the game's window
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   HWND window = nullptr;
   VkExtent2D extent = {};
};
} // namespace
#endif

std::optional<VkApplicationInfo> AdaptDxvk(const VkApplicationInfo& application, [[maybe_unused]] bool wants_nvidia)
{
   if (!HasNvidiaGpu())
      return std::nullopt;
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   // Not after Streamline has its device: no other gets one
   if (wants_nvidia && !bound_device.load() && ShowNvidia())
      Log::Info("FG DLSS-G: DXVK shows the game the NVIDIA GPU as such (DXVK_ENABLE_NVAPI)");
#endif
   VkApplicationInfo adapted = application;
   adapted.pEngineName = "Luma";
   Log::Info("Vulkan: NVIDIA's driver isn't told that the engine is DXVK, for which it breaks HDR and frame generation's presents");
   return adapted;
}

void RestoreDxvk()
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   if (shows_nvidia.exchange(false))
      SetEnvironmentVariableW(SHOW_NVIDIA, nullptr);
#endif
}

std::unique_ptr<Provider> CreateDlssG()
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   return std::make_unique<DlssGProvider>();
#else
   return nullptr;
#endif
}
} // namespace Vulkan
} // namespace FG
} // namespace Effects
} // namespace Luma
