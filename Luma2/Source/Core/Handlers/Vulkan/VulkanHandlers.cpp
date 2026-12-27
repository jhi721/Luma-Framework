#include "Handlers/Vulkan/VulkanHandlers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Compatibility/ReShade/ReShade.hpp"
#include "Compatibility/ReShade/Vulkan/VulkanReShade.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Display/DisplayKeys.hpp"
#include "Display/DisplayMode.hpp"
#include "Display/Vulkan/VulkanMirror.hpp"
#include "Display/Vulkan/VulkanPresentSemaphores.hpp"
#include "Display/Swapchain.hpp"
#include "Display/Vulkan/VulkanQueueTransfer.hpp"
#include "Display/Vulkan/VulkanSurface.hpp"
#include "Draw/Vulkan/VulkanDrawObjects.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/LowLatency/Vulkan/VulkanLowLatency.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Effects/SMAA/Vulkan/VulkanSmaa.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxSession.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Game/GameRegistry.hpp"
#include "Handlers/Handlers.hpp"
#include "Handlers/Vulkan/VulkanFeatureHandlers.hpp"
#include "Handlers/Vulkan/VulkanLateSwapchains.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/User32/User32DisplayHooks.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Log/Log.hpp"
#if DEVELOPMENT
#include "Mcp/McpServer.hpp"
#include "Profile/HitchRecorder.hpp"
#endif
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "System/JobQueue.hpp"
#include "System/Modules.hpp"
#include "System/MonitorDisplay.hpp"
#include "System/WindowPolicy.hpp"
#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/GpuTimer.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif
#include "Trace/Performance.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"
#include "UI/Vulkan/VulkanOverlay.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
#include "Validation/Vulkan/VulkanBufferAddresses.hpp"
#include "Validation/Vulkan/VulkanProgress.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"
#if DEVELOPMENT || TEST
#include "Shaders/ShaderDatabase.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
#if DEVELOPMENT
// Command buffers are recorded up to this many frames before they're submitted (DXVK's own thread, pre-recorded ones)
constexpr uint32_t CAPTURE_LEAD = 3;
#endif

struct Presented
{
   Display::Swapchain::Vulkan::SwapchainInfo info;
   uint32_t image_index = 0;
};

// Each step of a present takes the semaphores it waits for and gives it one of its own
struct PresentWaits
{
   explicit PresentWaits(const VkPresentInfoKHR& present) : semaphores(present.pWaitSemaphores, present.waitSemaphoreCount) {}

   PresentWaits(const PresentWaits&) = delete;
   PresentWaits& operator=(const PresentWaits&) = delete;

   void Follow(VkSemaphore semaphore)
   {
      if (semaphore != VK_NULL_HANDLE)
         last = semaphore;
      if (last != VK_NULL_HANDLE)
         semaphores = {&last, 1};
   }

   std::span<const VkSemaphore> semaphores;
   VkSemaphore last = VK_NULL_HANDLE; // Null when nothing was submitted
};

// What PrePresent leaves for the present below ReShade
struct LeftWork
{
   const Hooks::Vulkan::DeviceDispatch* dispatch = nullptr; // Null when there is none
   VkQueue queue = VK_NULL_HANDLE;
   std::vector<Presented> swapchains;
   bool ends_frame = false;
};

thread_local LeftWork left_work;
#if DEVELOPMENT
std::atomic<bool> reshade_ran = false; // Between Luma's work and the last present
#endif

CreatedInstance CreateInstance(const VkInstanceCreateInfo& asked, const VkInstance* instance, bool is_layer, PFN_vkGetInstanceProcAddr next_gipa, PFN_vkGetInstanceProcAddr loader_gipa,
   const std::function<VkResult(const VkInstanceCreateInfo& info)>& create)
{
   CreatedInstance created;
   VkInstanceCreateInfo game = asked;
   // As a layer there's no frame generation
   if (asked.pApplicationInfo)
      created.adapted = Effects::FG::Vulkan::AdaptApplication(*asked.pApplicationInfo, !is_layer, Display::Swapchain::ManagesOutput(Display::Swapchain::GetMode()));
   if (created.adapted)
      game.pApplicationInfo = &created.adapted->info;
   const Hooks::Vulkan::InstanceRequirements requirements(game, {.scales_swapchains = Display::Swapchain::StartsScaled(), .reports_lost_device = ReportsLostDevice()}, loader_gipa);
   if (is_layer)
      Validation::Vulkan::ReportNoLayer();
   const VkInstanceCreateInfo& required = (requirements.Get() ? *requirements.Get() : game);
   const Compatibility::ReShade::Vulkan::LayerRequest reshade(required, is_layer ? nullptr : next_gipa);
   if (const Validation::Vulkan::LayerRequest validated(reshade.Get() ? *reshade.Get() : required, is_layer ? nullptr : next_gipa); validated.Get())
   {
      created.result = create(*validated.Get());
      if (created.result == VK_SUCCESS)
      {
         created.api_version = requirements.GetApiVersion();
         Validation::Vulkan::WatchInstance(*instance, next_gipa);
         return created;
      }
      Log::Warning("Vulkan: the instance with the debug layer failed ({}), creating it without", int(created.result));
   }
   if (reshade.Get())
   {
      created.result = create(*reshade.Get());
      if (created.result == VK_SUCCESS)
      {
         created.api_version = requirements.GetApiVersion();
         return created;
      }
      Compatibility::ReShade::ReportNoLayer(std::format("the instance with its layer failed ({}): another ReShade is a layer already, or its ReShade.log says why", int(created.result)));
   }
   if (requirements.Get())
   {
      created.result = create(*requirements.Get());
      if (created.result == VK_SUCCESS)
      {
         created.api_version = requirements.GetApiVersion();
         return created;
      }
      Log::Warning("Vulkan: the instance with Luma's requirements failed ({}), creating the game's", int(created.result));
   }
   const VkApplicationInfo* application = game.pApplicationInfo;
   created.api_version = (application && application->apiVersion != 0 ? application->apiVersion : VK_API_VERSION_1_0);
   created.result = create(game);
   return created;
}

void PostCreateInstance(VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa, const CreatedInstance& created)
{
   if (const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> dispatch = (created.adapted ? Hooks::Vulkan::FindInstance(instance) : nullptr))
   {
      dispatch->is_dxvk_untold = true;
      dispatch->asked_for_nvidia = created.adapted->asked_for_nvidia;
   }
   Validation::Vulkan::WatchAddresses(instance, next_gipa);
}

void OnInstanceDestroyed(VkInstance instance)
{
   Validation::Vulkan::StopWatchingInstance(instance);
}

namespace {
// Luma.Display.SpoofSdrDisplay
template <typename Format>
VkResult GetSurfaceFormats(uint32_t* count, Format* formats, const std::function<VkResult(uint32_t* count, Format* formats)>& query)
{
   if (IsCreatingSwapchain() || !Settings::Get(Display::Keys::SPOOF_SDR_DISPLAY))
      return query(count, formats);
   return Display::Swapchain::Vulkan::GetSdrFormats(query, count, formats);
}

Hooks::Vulkan::FeatureNeeds GetDeviceNeeds(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch)
{
   return {.scales_swapchains = Display::Swapchain::StartsScaled(),
      .reports_lost_device = ReportsLostDevice(),
      .keeps_buffer_addresses = instance_dispatch && Validation::Vulkan::BufferAddresses::IsNeeded(physical_device, *instance_dispatch),
      .draws = Game::Registry::HasVulkanDrawCallbacks() || Resources::Samplers::IsNeeded(),
      .upgrades_images = Resources::Mirrors::IsNeeded()};
}
} // namespace

VkResult GetPhysicalDeviceSurfaceFormatsKHR(uint32_t* count, VkSurfaceFormatKHR* formats, const std::function<VkResult(uint32_t* count, VkSurfaceFormatKHR* formats)>& query)
{
   return GetSurfaceFormats(count, formats, query);
}

VkResult GetPhysicalDeviceSurfaceFormats2KHR(uint32_t* count, VkSurfaceFormat2KHR* formats, const std::function<VkResult(uint32_t* count, VkSurfaceFormat2KHR* formats)>& query)
{
   return GetSurfaceFormats(count, formats, query);
}

VkResult EnumerateDeviceExtensionProperties(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance_dispatch, uint32_t* count, VkExtensionProperties* properties)
{
   const PFN_vkEnumerateDeviceExtensionProperties next = instance_dispatch.enumerate_device_extension_properties;
   if (!instance_dispatch.is_dxvk)
      return next(physical_device, nullptr, count, properties);
   std::vector<std::string_view> hidden = Effects::FG::Vulkan::GetHiddenExtensions(physical_device, instance_dispatch);
   if (Display::Swapchain::UpgradesBuffer())
      hidden.push_back(VK_KHR_SWAPCHAIN_MUTABLE_FORMAT_EXTENSION_NAME);
   const bool sets = Hooks::Vulkan::BindsDxvkThroughSets(Game::Registry::HasVulkanDrawCallbacks(), Game::Registry::GetVulkanEventFunctions());
   if (sets)
      hidden.insert(hidden.end(), {VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME});
   if (static std::atomic<bool> told = false; !told.exchange(true))
   {
      const char* const reason = (sets ? "the mod runs code at the game's draws" : "the mod runs no code at the game's draws");
      Log::Info("Vulkan: DXVK binds {} ({})", sets ? "through descriptor sets, its descriptor heaps and buffers are off" : "as it chooses",
         Hooks::Vulkan::GetRequirementOptions().dxvk_sets ? "the mod's choice" : reason);
   }
   if (hidden.empty())
      return next(physical_device, nullptr, count, properties);
   uint32_t found_count = 0;
   if (const VkResult result = next(physical_device, nullptr, &found_count, nullptr); result != VK_SUCCESS)
      return result;
   std::vector<VkExtensionProperties> found(found_count);
   if (const VkResult result = next(physical_device, nullptr, &found_count, found.data()); result < VK_SUCCESS)
      return result;
   found.resize(found_count);
   std::erase_if(found, [&](const VkExtensionProperties& extension) { return std::ranges::contains(hidden, std::string_view(extension.extensionName)); });
   if (!properties)
   {
      *count = uint32_t(found.size());
      return VK_SUCCESS;
   }
   *count = std::min(*count, uint32_t(found.size()));
   std::copy_n(found.begin(), *count, properties);
   return *count < found.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

namespace {
CreatedDevice CreatePlannedDevice(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch, const VkDeviceCreateInfo& game,
   const std::function<VkResult(const VkDeviceCreateInfo& info)>& create)
{
   const auto try_create = [&](const VkDeviceCreateInfo& info) {
      CreatedDevice created = {.result = create(info)};
      if (created.result == VK_SUCCESS)
         created.creation = Hooks::Vulkan::GetCreation(info, physical_device, instance_dispatch, game);
      return created;
   };
   for (Effects::FG::Vulkan::DevicePlan& plan : Effects::FG::Vulkan::PlanDevice(physical_device, instance_dispatch, game))
   {
      if (!Effects::FG::Vulkan::Prepare(plan, physical_device, *instance_dispatch))
         continue;
      const Hooks::Vulkan::DeviceRequirements requirements(game, GetDeviceNeeds(physical_device, instance_dispatch), physical_device, instance_dispatch, &plan.additions);
      if (!requirements.GetRefusal().empty())
      {
         Effects::FG::Vulkan::ReportUnavailable(*plan.provider, requirements.GetRefusal());
         continue;
      }
      if (const std::string obstacle = Effects::FG::Vulkan::FindObstacle(*plan.provider, physical_device, *instance_dispatch); !obstacle.empty())
      {
         Effects::FG::Vulkan::ReportUnavailable(*plan.provider, obstacle);
         continue;
      }
      CreatedDevice created = try_create(requirements.Get() ? *requirements.Get() : game);
      if (created.result != VK_SUCCESS)
      {
         Effects::FG::Vulkan::ReportUnavailable(*plan.provider, std::format("the device with its requirements failed ({})", int(created.result)));
         continue;
      }
      created.plan = std::move(plan);
      created.queues = requirements.GetAddedQueues();
      return created;
   }
   const Hooks::Vulkan::DeviceRequirements requirements(game, GetDeviceNeeds(physical_device, instance_dispatch), physical_device, instance_dispatch);
   if (requirements.Get())
   {
      CreatedDevice created = try_create(*requirements.Get());
      if (created.result == VK_SUCCESS)
         return created;
      Log::Warning("Vulkan: the device with Luma's requirements failed ({}), creating the game's", int(created.result));
   }
   return try_create(game);
}
} // namespace

CreatedDevice CreateDevice(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch, const VkDeviceCreateInfo& game,
   const std::function<VkResult(const VkDeviceCreateInfo& info)>& create)
{
   CreatedDevice created = CreatePlannedDevice(physical_device, instance_dispatch, game, create);
   Effects::FG::Vulkan::RestoreEnvironment();
   return created;
}

void PostCreateDevice(VkDevice device, VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch, [[maybe_unused]] const VkDeviceCreateInfo& game, CreatedDevice&& created)
{
   if (created.plan.provider)
      Effects::FG::Vulkan::OnCreateDevice(device, std::move(created.plan), created.queues);
   Tracking::Vulkan::OnCreateDevice(device);
   Tracking::Vulkan::Splits::OnCreateDevice(device);
   Validation::Vulkan::Progress::OnCreateDevice(device);
   Validation::Vulkan::BufferAddresses::OnCreateDevice(device);
#if DEVELOPMENT
   Trace::Stats::Vulkan::RecordDevice(physical_device, game);
#endif
   Hooks::Scope::Guard scope;
   std::string details;
   if (instance_dispatch && instance_dispatch->get_physical_device_properties && physical_device)
   {
      VkPhysicalDeviceProperties props = {};
      instance_dispatch->get_physical_device_properties(physical_device, &props);
      details = std::format("{}, Vulkan {}.{}.{}", props.deviceName, VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
         VK_VERSION_PATCH(props.apiVersion));
   }
   // The debug layer came with the instance (Validation::Vulkan)
   HandlePostCreateDevice<Api::Vulkan>(
      device, details, [] {},
      [device] {
         Resources::Database::Vulkan::OnCreateDevice(device);
         Resources::CBufferReadback::Vulkan::OnCreateDevice(device);
         Draw::Vulkan::OnCreateDevice(device);
         Effects::SR::Vulkan::OnCreateDevice(device);
         Resources::Samplers::Vulkan::OnCreateDevice(device);
      });
   Validation::Vulkan::WatchDevice(device);
   Effects::MotionVectors::Vulkan::OnCreateDevice(device);
   Resources::Upgrade::Vulkan::OnCreateDevice(device);
   Shaders::Variants::Vulkan::OnCreateDevice(device);
   Shaders::Variants::Vulkan::ShaderObjects::OnCreateDevice(device);
}

bool IsCreatingSwapchain()
{
   return Display::Swapchain::Vulkan::IsCreatingSwapchain();
}

namespace {
// The present mode a mod's on_create_swapchain asked for with DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING or without it
void ChangePresentMode(const Hooks::Vulkan::DeviceDispatch& dispatch, const Hooks::Vulkan::InstanceDispatch& instance, bool tearing, VkSwapchainCreateInfoKHR& info)
{
   if (Utils::Vulkan::FindInChain<VkSwapchainPresentModesCreateInfoEXT>(info.pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT))
   {
      Log::Warning("Game: on_create_swapchain can't change the present mode, the game switches between several");
      return;
   }
   uint32_t count = 0;
   if (!instance.get_physical_device_surface_present_modes ||
      instance.get_physical_device_surface_present_modes(dispatch.physical_device, info.surface, &count, nullptr) != VK_SUCCESS)
      return;
   std::vector<VkPresentModeKHR> modes(count);
   if (instance.get_physical_device_surface_present_modes(dispatch.physical_device, info.surface, &count, modes.data()) != VK_SUCCESS)
      return;
   modes.resize(count);
   const VkPresentModeKHR mode = Display::Swapchain::Vulkan::FindPresentMode(info.presentMode, tearing, modes);
   if (mode == info.presentMode)
      Log::Warning("Game: on_create_swapchain asks for tearing, the surface has no present mode for it");
   info.presentMode = mode;
}

// What Luma's graphics work needs of its images, and Game::Events::on_create_swapchain, which may change `info`. `families` lives as long as `info`.
// Returns whether the mod wants the game's exclusive fullscreen replaced.
bool PreCreateSwapchain(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainCreateInfoKHR& info, std::vector<uint32_t>& families)
{
   // Luma makes its views of the images right away, which one without memory until its first acquire can't have
   info.flags &= ~VkSwapchainCreateFlagsKHR(VK_SWAPCHAIN_CREATE_DEFERRED_MEMORY_ALLOCATION_BIT_EXT);
   // One the game only shares between queues without graphics
   if (info.imageSharingMode == VK_SHARING_MODE_CONCURRENT && dispatch.creation.HasGraphics())
   {
      families.assign(info.pQueueFamilyIndices, info.pQueueFamilyIndices + info.queueFamilyIndexCount);
      if (!std::ranges::contains(families, dispatch.graphics_queue_family))
         families.push_back(dispatch.graphics_queue_family);
      info.queueFamilyIndexCount = uint32_t(families.size());
      info.pQueueFamilyIndices = families.data();
   }
   const auto callback = Game::Registry::GetEvents().on_create_swapchain;
   if (!callback)
      return false;
   Hooks::Scope::Guard scope;
   const Game::SwapchainDesc game = {.api = Api::Vulkan,
      .format = Utils::Format::Vulkan::ToDXGI(info.imageFormat),
      .buffer_count = info.minImageCount,
      .flags = Display::Swapchain::Vulkan::IsTearing(info.presentMode) ? UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) : 0u,
      .windowed = !Display::Swapchain::Vulkan::AsksExclusive(info),
      .resize = info.oldSwapchain != VK_NULL_HANDLE};
   Game::SwapchainDesc desc = game;
   callback(desc);
   if (desc.format != game.format)
      Log::Warning("Game: on_create_swapchain can't change the format on Vulkan, the game's views name it (Display::Swapchain::Options::upgrade_buffer does)");
   if ((desc.flags ^ game.flags) & ~UINT(DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING))
      Log::Warning("Game: on_create_swapchain can only change the tearing flag on Vulkan");
   if (desc.swap_effect != game.swap_effect || desc.sample_count != game.sample_count)
      Log::Warning("Game: on_create_swapchain's swap effect and sample count have no meaning on Vulkan");
   if (!desc.windowed && game.windowed)
      Log::Warning("Game: on_create_swapchain can't give a game exclusive fullscreen on Vulkan");
   const bool replaces_exclusive = desc.windowed && !game.windowed;
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   if (instance && ((desc.flags ^ game.flags) & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING))
      ChangePresentMode(dispatch, *instance, (desc.flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0, info);
   VkSurfaceCapabilitiesKHR surface = {};
   if (desc.buffer_count == game.buffer_count || !instance || !instance->get_physical_device_surface_capabilities ||
      instance->get_physical_device_surface_capabilities(dispatch.physical_device, info.surface, &surface) != VK_SUCCESS)
      return replaces_exclusive;
   // No maximum is 0
   const uint32_t most = std::max(surface.maxImageCount == 0 ? UINT32_MAX : surface.maxImageCount, surface.minImageCount);
   info.minImageCount = std::clamp(desc.buffer_count, surface.minImageCount, most);
   return replaces_exclusive;
}

// `game` is what the game asked for
void PostCreateSwapchain(const Hooks::Vulkan::DeviceDispatch& dispatch, const Display::Swapchain::Vulkan::SwapchainInfo& info, const VkSwapchainCreateInfoKHR& game)
{
   const bool resize = game.oldSwapchain != VK_NULL_HANDLE;
   Display::Swapchain::Vulkan::TrackCreated(info);
   const std::string_view path_name = Display::Swapchain::Vulkan::GetName(info.path);
   Log::Info("Vulkan: {} swapchain {} {} ({}x{}, format {}, color space {}, {} images, window {}, dxgi {})", path_name,
      reinterpret_cast<const void*>(info.swapchain), resize ? "recreated" : "created", info.width, info.height, uint32_t(info.format),
      uint32_t(info.color_space), info.image_count, static_cast<void*>(info.window), info.dxgi_swapchain);

   System::Modules::LogOverlays();
   const std::string api_label = info.path == Display::Swapchain::Vulkan::PresentationPath::VulkanOnDxgi ? "Vulkan (DXGI)" : "Vulkan";
   Trace::SetSwapchain({(uint64_t)info.swapchain, api_label, info.width, info.height, uint32_t(Utils::Format::Vulkan::ToDXGI(info.format)), info.image_count, uint64_t(uintptr_t(info.device))});

   DeviceData* const data = Devices::Find(info.device);
   if (data)
   {
      data->SetOutputResolution({game.imageExtent.width, game.imageExtent.height});
      if (info.window)
      {
         MONITORINFO monitor = {.cbSize = sizeof(monitor)};
         GetMonitorInfoW(MonitorFromWindow(info.window, MONITOR_DEFAULTTONEAREST), &monitor);
         data->SetSwapchainResolution({info.width, info.height},
            {uint32_t(monitor.rcMonitor.right - monitor.rcMonitor.left), uint32_t(monitor.rcMonitor.bottom - monitor.rcMonitor.top)});
      }
   }

   if (info.window)
   {
      // The game made its window for a display mode it didn't get
      if (Display::Swapchain::IsBorderless() && Hooks::DisplaySettings::User32::IsModeKept())
         System::Window::MakeBorderless(info.window);
      System::Window::SetFocusLossSuppression(info.window, Display::Swapchain::SuppressesFocusLoss());
   }

   // The game's image is shown as the game made it otherwise: shaders are told it's SDR
   if (!Display::Swapchain::Vulkan::ApplyOutputMode(info.device, info.swapchain))
      Display::DisplayMode::SetUnmanaged();

   if (data)
      Game::Registry::Call(Game::Registry::GetEvents().on_init_swapchain, *data, nullptr, resize);
   Game::Registry::Call(Game::Registry::GetVulkanEvents().on_init_swapchain, dispatch.device, game, info.swapchain);
}

void OnDestroySwapchain(VkDevice device, VkSwapchainKHR swapchain)
{
   if (Display::Swapchain::Vulkan::Find(device, swapchain))
   {
      Game::Registry::Call(Game::Registry::GetEvents().on_destroy_swapchain, nullptr);
      Game::Registry::Call(Game::Registry::GetVulkanEvents().on_destroy_swapchain, device, swapchain);
   }
   Effects::LowLatency::Vulkan::OnSwapchainDestroyed(device, swapchain);
   UI::Vulkan::DetachFromSwapchain(device, swapchain);
   Display::Swapchain::Vulkan::DestroyPresentSemaphores(device, swapchain);
   Trace::RemoveSwapchain((uint64_t)swapchain, uintptr_t(device));
   Display::Swapchain::Vulkan::RemoveTransfer(device, swapchain);
   Display::Swapchain::Vulkan::RemoveMirror(device, swapchain);
   Display::Swapchain::Vulkan::TrackDestroyed(device, swapchain);
   Log::Info("Vulkan: swapchain {} destroyed", reinterpret_cast<const void*>(swapchain));
}

// After one is gone that no other replaces: the last one's monitor gets its own output mode back
void ReleaseOutput()
{
   if (!Display::Swapchain::Vulkan::HasSwapchains())
      System::Display::UpdateHdr10PlusGaming(nullptr, false);
}

// Everything Luma has on the swapchain
void ReleaseSwapchain(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   if (Effects::FG::Vulkan::OwnsSwapchain(dispatch, swapchain))
      Effects::FG::Vulkan::Suspend(dispatch);
   OnDestroySwapchain(dispatch.device, swapchain);
   if (!dispatch.objects)
      return;
   for (const VkImage image : dispatch.upgrades ? dispatch.GetSwapchainImages(swapchain) : std::vector<VkImage>())
   {
      // NVIDIA's driver gives a retired swapchain's handles to new images while it still exists
      if (const std::shared_ptr<const Tracking::Vulkan::Image> tracked = dispatch.objects->images.Find(image); tracked && tracked->swapchain == swapchain)
         Resources::Upgrade::Vulkan::RemoveImage(*dispatch.upgrades, image);
   }
   Tracking::Vulkan::RemoveSwapchainImages(*dispatch.objects, swapchain);
}

void DestroySwapchain(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator)
{
   ReleaseSwapchain(dispatch, swapchain);
   ReleaseOutput();
   dispatch.destroy_swapchain(dispatch.device, swapchain, allocator);
}

// See TakeFinished
void DestroyLateSwapchains(VkDevice device, VkSurfaceKHR surface, uint64_t timeout_ns)
{
   while (const std::optional<LateSwapchains::Entry> late = LateSwapchains::TakeFinished(device, surface, timeout_ns))
   {
      if (const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(late->device))
         DestroySwapchain(*dispatch, late->swapchain, late->allocator ? &*late->allocator : nullptr);
   }
}
} // namespace

VkResult CreateSwapchainKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkSwapchainCreateInfoKHR& create_info, const VkAllocationCallbacks* allocator,
   VkSwapchainKHR* swapchain)
{
   namespace Swapchains = Display::Swapchain::Vulkan;
   VkSwapchainCreateInfoKHR game_info = create_info;
   std::vector<uint32_t> families;
   const bool windowed = PreCreateSwapchain(dispatch, game_info, families);
   const HWND window = Hooks::Vulkan::FindSurfaceWindow(game_info.surface);
   const VkSwapchainCreateInfoKHR told_info = game_info; // For the events, with the old swapchain
   if (Effects::FG::Vulkan::OwnsSwapchain(dispatch, game_info.oldSwapchain))
   {
      Hooks::Scope::Guard scope;
      Effects::FG::Vulkan::Suspend(dispatch);
      std::shared_ptr<const void> game_images = Swapchains::RetireMirror(device, game_info.oldSwapchain);
      ReleaseSwapchain(dispatch, game_info.oldSwapchain);
      Effects::FG::Vulkan::Retire(dispatch, game_info.oldSwapchain, std::move(game_images));
   }
   if (Effects::FG::Vulkan::IsRetired(dispatch, game_info.oldSwapchain))
      game_info.oldSwapchain = VK_NULL_HANDLE;
   {
      Hooks::Scope::Guard scope;
      DestroyLateSwapchains(device, VK_NULL_HANDLE, 0);
   }
   if (game_info.oldSwapchain == VK_NULL_HANDLE)
      game_info.oldSwapchain = LateSwapchains::Replace(game_info.surface);
   Swapchains::Request request;
   Swapchains::MakeRequest(dispatch, game_info, window, windowed, request);
   VkSwapchainCreateInfoKHR used_info = request.info;
#if DEVELOPMENT
   if (dispatch.objects)
      used_info = Tracking::Vulkan::GetReadableInfo(dispatch, request.info); // For the readbacks
#endif
   const void* captured_dxgi = nullptr;
   // Do not enter Scope::Guard here so DXGIHooks can observe driver-internal Vulkan-on-DXGI swapchain creation
   const auto create = [&] {
      Swapchains::CreationScope creation_scope(device, window);
      if (request.managed && dispatch.frame_generation)
         *swapchain = Effects::FG::Vulkan::CreateSwapchain(dispatch, used_info, window);
      const bool has_provider = request.managed && dispatch.frame_generation && *swapchain != VK_NULL_HANDLE;
      if (!has_provider)
         Swapchains::FallBackToSdr(dispatch, game_info, request, used_info);
      const VkResult created = (has_provider ? VK_SUCCESS : dispatch.create_swapchain(device, &used_info, allocator, swapchain));
      captured_dxgi = creation_scope.captured_dxgi_swapchain;
      return created;
   };
   VkResult result = create();
   std::vector<VkImage> images;
   if (result == VK_SUCCESS)
   {
      Hooks::Scope::Guard scope;
      images = dispatch.GetSwapchainImages(*swapchain);
      if (request.managed && !Swapchains::AddMirror(dispatch, *swapchain, game_info, request, window, images))
      {
         dispatch.destroy_swapchain(device, *swapchain, allocator); // Also a provider's: its device has frame generation's function
         *swapchain = VK_NULL_HANDLE;
         result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
   }
   // As the game asked if the driver refuses Luma's, or Luma can't present to it
   if (result != VK_SUCCESS && (request.managed || used_info.imageUsage != game_info.imageUsage || used_info.pNext != game_info.pNext))
   {
      Log::Warning("Vulkan: Luma's swapchain failed ({}), creating the game's", int(result));
      request.managed = false;
      used_info = game_info;
      // Vulkan retires the old swapchain even when its replacement fails, and a retired one can't be given again
      used_info.oldSwapchain = VK_NULL_HANDLE;
      result = create();
      // It wasn't retired if the call didn't get to the driver, and still has the window: VK_ERROR_NATIVE_WINDOW_IN_USE_KHR from NVIDIA's,
      // VK_ERROR_FORMAT_NOT_SUPPORTED from AMD's
      constexpr std::array OTHER_CAUSES = {VK_SUCCESS, VK_ERROR_DEVICE_LOST, VK_ERROR_SURFACE_LOST_KHR, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY};
      if (game_info.oldSwapchain != VK_NULL_HANDLE && !std::ranges::contains(OTHER_CAUSES, result))
      {
         used_info.oldSwapchain = game_info.oldSwapchain;
         result = create();
      }
      if (result == VK_SUCCESS)
         images = dispatch.GetSwapchainImages(*swapchain);
   }
   if (result != VK_SUCCESS)
   {
      ReleaseOutput(); // Frame generation's old one is gone already
      return result;
   }

   Hooks::Scope::Guard scope;
   Resources::Upgrade::Vulkan::SetSwapchain(dispatch, game_info, request.managed ? Swapchains::GetGameImagesInfo(dispatch, game_info).imageFormat : used_info.imageFormat);
   if (dispatch.objects)
   {
      for (const VkImage image : request.managed || used_info.imageUsage == game_info.imageUsage ? std::span<const VkImage>() : images)
         Resources::Upgrade::Vulkan::AddSwapchainImage(dispatch, image, game_info, used_info.imageFormat, used_info.imageUsage);
      Tracking::Vulkan::AddSwapchainImages(*dispatch.objects, *swapchain, used_info, images);
      if (request.managed)
         Tracking::Vulkan::AddSwapchainImages(*dispatch.objects, *swapchain, Swapchains::GetGameImagesInfo(dispatch, game_info), Swapchains::GetGameImages(device, *swapchain),
            game_info.imageFormat);
   }
   const Swapchains::SwapchainInfo info = {
      .swapchain = *swapchain,
      .device = device,
      .surface = game_info.surface,
      .window = window,
      .width = used_info.imageExtent.width,
      .height = used_info.imageExtent.height,
      .format = used_info.imageFormat,
      .color_space = used_info.imageColorSpace,
      .present_mode = used_info.presentMode,
      .image_count = uint32_t(images.size()),
      .path = captured_dxgi ? Swapchains::PresentationPath::VulkanOnDxgi : Swapchains::PresentationPath::NativeVulkan,
      .dxgi_swapchain = captured_dxgi,
      .present_layout = Effects::FG::Vulkan::GetPresentLayout(dispatch, *swapchain),
      .low_latency = !Effects::FG::Vulkan::OwnsSwapchain(dispatch, *swapchain) && Swapchains::HasLatencyMode(dispatch, used_info),
      .concurrent = used_info.imageSharingMode == VK_SHARING_MODE_CONCURRENT,
      .exclusive_replaced = request.exclusive_replaced && !Swapchains::AsksExclusive(used_info),
   };
   PostCreateSwapchain(dispatch, info, told_info);
   return result;
}

VkResult GetSwapchainImagesKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images)
{
   const std::vector<VkImage> game_images = Display::Swapchain::Vulkan::GetGameImages(device, swapchain);
   if (game_images.empty())
      return dispatch.get_swapchain_images(device, swapchain, count, images);
   if (!images)
   {
      *count = uint32_t(game_images.size());
      return VK_SUCCESS;
   }
   *count = std::min(*count, uint32_t(game_images.size()));
   std::copy_n(game_images.begin(), *count, images);
   return *count < game_images.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

void DestroySwapchainKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator)
{
   if (Effects::FG::Vulkan::ForgetRetired(dispatch, swapchain))
      return;
   if (swapchain == VK_NULL_HANDLE)
      return;
   // Usually it's over: the game waited for its own. Frame generation has a swapchain of its own, which waits by itself.
   const std::optional<Display::Swapchain::Vulkan::SwapchainInfo> info = Display::Swapchain::Vulkan::Find(device, swapchain);
   if (info && !Effects::FG::Vulkan::OwnsSwapchain(dispatch, swapchain) && !WaitForSwapchain(device, swapchain, 100'000'000))
   {
      Log::Info("Vulkan: swapchain {} stays until the GPU is done with it", reinterpret_cast<const void*>(swapchain));
      LateSwapchains::Add({.device = device,
         .swapchain = swapchain,
         .surface = info->surface,
         .allocator = allocator ? std::optional(*allocator) : std::nullopt,
         .replaced = Display::Swapchain::Vulkan::IsReplaced(device, swapchain)});
      return;
   }
   DestroySwapchain(dispatch, swapchain, allocator);
}

bool WaitForSwapchain(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout_ns)
{
   return UI::Vulkan::WaitForWork(device, swapchain, timeout_ns) && Display::Swapchain::Vulkan::WaitForMirror(device, swapchain, timeout_ns) &&
      Display::Swapchain::Vulkan::WaitForTransfer(device, swapchain, timeout_ns);
}

bool PreDestroySurfaceKHR(VkSurfaceKHR surface)
{
   DestroyLateSwapchains(VK_NULL_HANDLE, surface, 2'000'000'000);
   if (!LateSwapchains::Has(surface))
      return false;
   Log::Warning("Vulkan: a surface stays, the GPU still works on a swapchain of it that the game destroyed");
   return true;
}

bool PreSetHdrMetadataEXT(VkDevice device, VkSwapchainKHR swapchain)
{
   return Settings::Get(Display::Keys::SPOOF_SDR_DISPLAY) || Display::Swapchain::Vulkan::HasMirror(device, swapchain);
}

namespace {
// Exclusive fullscreen that a borderless window replaced: the swapchain was made without it
bool ReplacesExclusive(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   const std::optional<Display::Swapchain::Vulkan::SwapchainInfo> info = Display::Swapchain::Vulkan::Find(dispatch.device, swapchain);
   return info ? info->exclusive_replaced : Effects::FG::Vulkan::IsRetired(dispatch, swapchain);
}
} // namespace

bool PreAcquireFullScreenExclusiveModeEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkSwapchainKHR swapchain)
{
   if (!ReplacesExclusive(dispatch, swapchain))
      return false;
   if (const std::optional<Display::Swapchain::Vulkan::SwapchainInfo> info = Display::Swapchain::Vulkan::Find(device, swapchain))
      System::Window::MakeBorderless(info->window);
   return true;
}

bool PreReleaseFullScreenExclusiveModeEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   return ReplacesExclusive(dispatch, swapchain); // The window stays: a Vulkan game changes its own
}

void OnDeviceDestroyed(const Hooks::Vulkan::DeviceDispatch& dispatch)
{
   const VkDevice device = dispatch.device;
   DestroyLateSwapchains(device, VK_NULL_HANDLE, UINT64_MAX); // The game's own work is over, and so is Luma's soon
   Shaders::Variants::Vulkan::ShaderObjects::OnDestroyDevice(device);
   Shaders::Variants::Vulkan::OnDestroyDevice(device);
   HandleOnDeviceDestroyed<Api::Vulkan>(
      device,
      [&] {
         Effects::LowLatency::Vulkan::ReleaseDeviceObjects(device);
         Effects::FG::Vulkan::Suspend(dispatch);
         Effects::SMAA::Vulkan::ReleaseDeviceObjects(device);
         UI::Vulkan::DetachFromDevice(device);
         Display::Swapchain::Vulkan::DestroyPresentSemaphores(device);
         Display::Swapchain::Vulkan::RemoveTransfers(device);
         Display::Swapchain::Vulkan::RemoveMirrors(device);
         Display::Swapchain::Vulkan::ForgetDevice(device);
         Trace::RemoveSwapchains(uintptr_t(device));
         ReleaseOutput();
      },
      [] {});
   Resources::Upgrade::Vulkan::OnDestroyDevice(device);
#if DEVELOPMENT
   Trace::GpuTimer::Release(dispatch);
   Trace::DebugDraw::Vulkan::Release(device);
   Trace::Readback::Vulkan::OnDestroyDevice(dispatch);
   Trace::Stats::Vulkan::ForgetDevice(device);
#endif
   Tracking::Vulkan::OnDestroyDevice(device);
   Tracking::Vulkan::Splits::OnDestroyDevice(dispatch);
   // After: the command buffers held on to them
   Effects::MotionVectors::Vulkan::OnDestroyDevice(dispatch);
   Effects::SR::Vulkan::OnDestroyDevice(dispatch);
   Draw::Vulkan::OnDestroyDevice(dispatch);
   Resources::Samplers::Vulkan::OnDestroyDevice(dispatch);
   Resources::CBufferReadback::Vulkan::OnDestroyDevice(dispatch);
   Resources::Database::Vulkan::OnDestroyDevice(dispatch);
   Effects::FG::Vulkan::OnDestroyDevice(dispatch);
   Effects::SR::Vulkan::NgxSession::OnDestroyDevice(device);
   Validation::Vulkan::Progress::OnDestroyDevice(dispatch);
   Validation::Vulkan::BufferAddresses::OnDestroyDevice(device);
}

void OnDeviceLost(const Hooks::Vulkan::DeviceDispatch& dispatch, const char* function)
{
   Validation::Vulkan::ReportDeviceLost(dispatch, function);
}

void PreSetDebugUtilsObjectNameEXT(const VkDebugUtilsObjectNameInfoEXT& info)
{
   Validation::Vulkan::NameObject(info);
}

void OnGameLatencyCall()
{
   Effects::LowLatency::Vulkan::CountGameCall();
}

namespace {
// After the overlay and the images' way back to the present's queue. `waits`: null when the present doesn't go on to the driver.
void EndPresentWork(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, std::span<const Presented> swapchains, bool ends_frame, PresentWaits* waits)
{
#if DEVELOPMENT
   Trace::Capture::StartRequestedFrame(CAPTURE_LEAD);
#endif
   if (ends_frame)
      Resources::Database::ClearFrameTags(dispatch.device);
   Resources::LumaCBuffers::MarkSettingsDirty();
   if (!waits)
      return;
   // After Luma's last work of the frame: its GPU end is timed. Frame generation's swapchain is the main window's.
   const auto generated = std::ranges::find_if(swapchains, [&](const Presented& presented) { return Effects::FG::Vulkan::OwnsSwapchain(dispatch, presented.info.swapchain); });
   const Presented& main = (generated == swapchains.end() ? swapchains.front() : *generated);
   waits->Follow(Effects::LowLatency::Vulkan::BeginPresent(dispatch, queue, main.info, main.image_index, waits->semaphores));
}

// Runs per-frame Core work, Game::Events::on_present, and draws Luma's composition and overlay on every swapchain of the present.
// Returns the semaphore the present has to wait for instead of its own if work was submitted, else VK_NULL_HANDLE.
VkSemaphore PrePresent(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, const VkPresentInfoKHR& present)
{
   std::vector<Presented> swapchains;
   for (uint32_t i = 0; i < present.swapchainCount; i++)
   {
      if (const std::optional<Display::Swapchain::Vulkan::SwapchainInfo> info = Display::Swapchain::Vulkan::Find(dispatch.device, present.pSwapchains[i]))
         swapchains.push_back({*info, present.pImageIndices[i]});
   }
   if (swapchains.empty())
      return VK_NULL_HANDLE;
   const std::span<const VkSwapchainKHR> handles = {present.pSwapchains, present.swapchainCount};
   const bool ends_frame = Effects::FG::Vulkan::EndsFrame(dispatch, handles);

   Trace::RecordPresent();
   Compatibility::ReShade::CheckHookOrderAtFirstPresent();
#if DEVELOPMENT
   Profile::HitchRecorder::OnPresent();
   if (Trace::GpuTimer::IsNeeded())
      Trace::GpuTimer::Mark(dispatch, queue);
   Trace::Vulkan::ReadBackTracked();
   Trace::Readback::CompletePending();
#endif
   Settings::ApplyQueued();
#if DEVELOPMENT
   Mcp::RunPendingJobs();
#endif
   System::Jobs::RunFinished();
   Shaders::Patching::PublishCompleted();
   Shaders::Variants::Vulkan::UpdateVariants(dispatch);
#if DEVELOPMENT || TEST
   Shaders::Database::QueueDumps();
#endif
   Shaders::CountFrame(dispatch.device);
   if (DeviceData* data = Devices::Find(dispatch.device))
   {
      Game::Registry::Call(Game::Registry::GetEvents().on_present, *data, nullptr);
      for (const Presented& presented : swapchains)
         Game::Registry::Call(Game::Registry::GetVulkanEvents().on_present, presented.info.swapchain, queue);
      if (ends_frame && Effects::SR::IsNeeded())
         Effects::SR::UpdateAtPresent(dispatch.device);
      if (Effects::FG::IsNeeded())
         Effects::FG::Vulkan::UpdateAtPresent(dispatch, handles);
      if (ends_frame)
         data->AdvanceFrame();
   }
   Resources::Upgrade::Vulkan::Live::OnPresent(dispatch, queue);
   // One of another thread may be the next frame's already: DXVK records on one and presents on another
   if (Resources::Scaling::IsNeeded() && Resources::Scaling::IsActiveOnCurrentThread(dispatch.device))
      Resources::Scaling::ResetFrame(dispatch.device);

#if DEVELOPMENT
   Trace::Stats::Vulkan::CountFrame();
   Trace::Stats::Vulkan::CountMemoryFrame();
#endif
   // As on DXGI: a switch of the game's own HDR option this frame, its on_present included
   Display::DisplayMode::Update();
   PresentWaits waits(present);
   // Luma draws on the game's graphics queue if this one has no graphics
   Display::Swapchain::Vulkan::QueueTransfer transfer(dispatch, queue);
   for (const Presented& presented : swapchains)
      transfer.Add(presented.info, presented.image_index);
   waits.Follow(transfer.Begin(waits.semaphores));
   const VkQueue draw_queue = transfer.GetDrawQueue();
   for (const Presented& presented : swapchains)
   {
      const VkSemaphore composed =
         draw_queue != VK_NULL_HANDLE ? Display::Swapchain::Vulkan::Compose(dispatch, presented.info.swapchain, draw_queue, presented.image_index, waits.semaphores) : VK_NULL_HANDLE;
      Display::Swapchain::Vulkan::RecordStatus(presented.info, composed != VK_NULL_HANDLE);
      if (composed != VK_NULL_HANDLE)
         transfer.OnComposed(presented.info.swapchain);
      waits.Follow(composed);
   }
#if DEVELOPMENT
   // As on DXGI, composition is a part of the frame it shows. One entry stands for what ReShade's layer did below Luma
   if (reshade_ran.exchange(false) && Trace::Capture::IsCapturing())
      Trace::Capture::Add({.type = Trace::Capture::EventType::ThirdPartyWork, .name = std::string(Trace::Capture::PRESENT_WORK_NAME)});
   Trace::Capture::FinishFrame();
   Trace::DebugDraw::ResetFrame();
   if (dispatch.objects)
   {
      std::vector<Trace::Readback::Vulkan::PresentedImage> images;
      for (const Presented& presented : swapchains)
         images.push_back({presented.info.swapchain, presented.image_index, presented.info.present_layout});
      waits.Follow(Trace::Readback::Vulkan::ReadBack(dispatch, draw_queue != VK_NULL_HANDLE ? draw_queue : queue, images, waits.semaphores));
   }
#endif
   // On top of what ReShade draws, unless the images have to go back to another queue before it or frame generation presents them on its own
   if (draw_queue == queue && Compatibility::ReShade::Vulkan::RunsBelow(dispatch.device) &&
      std::ranges::none_of(swapchains, [&](const Presented& presented) { return Effects::FG::Vulkan::OwnsSwapchain(dispatch, presented.info.swapchain); }))
   {
      left_work = {&dispatch, queue, std::move(swapchains), ends_frame};
      return waits.last;
   }
   Compatibility::ReShade::RecordWhereOverlayDrew(false);
   for (const Presented& presented : swapchains)
   {
      if (draw_queue != VK_NULL_HANDLE)
         waits.Follow(UI::Vulkan::DrawOverlay(dispatch, presented.info, draw_queue, presented.image_index, waits.semaphores));
   }
   waits.Follow(transfer.End(waits.semaphores));
   EndPresentWork(dispatch, queue, swapchains, ends_frame, &waits);
   return waits.last;
}

// Game::Events::on_post_present, for a present that succeeded
void PostPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, const VkPresentInfoKHR& present, VkResult result)
{
   const std::span swapchains(present.pSwapchains, present.swapchainCount);
   // ReShade didn't pass the present on: the frame still ends
   if (const LeftWork work = std::exchange(left_work, {}); work.dispatch)
      EndPresentWork(*work.dispatch, work.queue, work.swapchains, work.ends_frame, nullptr);
   UI::Vulkan::RenderDetachedOverlay(dispatch.device, swapchains);
   if (result < VK_SUCCESS || std::ranges::none_of(swapchains, [&](VkSwapchainKHR swapchain) { return Display::Swapchain::Vulkan::Find(dispatch.device, swapchain).has_value(); }))
      return;
   // After FG's status: how many frames this present put on screen
   if (Effects::FG::Vulkan::EndsFrame(dispatch, swapchains) && !Effects::LowLatency::Vulkan::HasD3DPresents())
      Trace::Performance::RecordPresent(Effects::FG::GetRuntimeInfo().presented_frames);
   const auto callback = Game::Registry::GetEvents().on_post_present;
   if (DeviceData* const data = callback ? Devices::Find(dispatch.device) : nullptr)
      callback(*data, nullptr);
}
} // namespace

PresentBelowReShade::PresentBelowReShade(VkQueue queue, VkPresentInfoKHR& present)
{
   if (!left_work.dispatch || queue != left_work.queue || present.swapchainCount != left_work.swapchains.size() ||
      !std::ranges::contains(left_work.swapchains, present.pSwapchains[0], [](const Presented& presented) { return presented.info.swapchain; }))
      return;
   const LeftWork work = std::exchange(left_work, {});
   Hooks::Scope::Guard scope;
#if DEVELOPMENT
   reshade_ran = true;
#endif
   PresentWaits waits(present);
   for (const Presented& presented : work.swapchains)
      waits.Follow(UI::Vulkan::DrawOverlay(*work.dispatch, presented.info, queue, presented.image_index, waits.semaphores));
   Compatibility::ReShade::RecordWhereOverlayDrew(true);
   EndPresentWork(*work.dispatch, queue, work.swapchains, work.ends_frame, &waits);
   if (waits.last != VK_NULL_HANDLE)
   {
      semaphore = waits.last;
      present.waitSemaphoreCount = 1;
      present.pWaitSemaphores = &semaphore;
   }
}

VkResult QueuePresentKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, bool from_game, VkQueue queue, const VkPresentInfoKHR* present_info)
{
   Effects::SR::Vulkan::FinishDraws(dispatch);
   const auto present = [&](const VkPresentInfoKHR* info) {
      const Hooks::Vulkan::QueueCall call(dispatch, queue, Hooks::Vulkan::QueueCall::Kind::Present);
      return dispatch.queue_present(queue, info);
   };
   if (!present_info || present_info->swapchainCount == 0 || !from_game)
      return present(present_info);

   Hooks::Scope::Guard scope;
   DestroyLateSwapchains(dispatch.device, VK_NULL_HANDLE, 0);
   VkPresentInfoKHR modified = *present_info;
   const VkSemaphore semaphore = PrePresent(dispatch, queue, *present_info);
   if (semaphore != VK_NULL_HANDLE)
   {
      modified.waitSemaphoreCount = 1;
      modified.pWaitSemaphores = &semaphore;
   }
   VkPresentIdKHR ids;
   Effects::LowLatency::Vulkan::AddPresentId(dispatch, modified, ids);
   const VkResult result = present(&modified);
   if (result == VK_ERROR_DEVICE_LOST)
      Validation::Vulkan::ReportDeviceLost(dispatch, "vkQueuePresentKHR");
   PostPresent(dispatch, *present_info, result);
   // Last, it can sleep: the game's next frame starts when it returns
   Effects::LowLatency::Vulkan::FinishPresent(dispatch, *present_info);
   return Display::Swapchain::Vulkan::AskForReplacement(dispatch.device, *present_info, result);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
