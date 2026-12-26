#include "Handlers/Vulkan/VulkanHandlers.hpp"

#include <algorithm>
#include <atomic>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Compatibility/ReShade/ReShade.hpp"
#include "Compatibility/ReShade/Vulkan/VulkanReShade.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Display/DisplayMode.hpp"
#include "Display/Vulkan/VulkanMirror.hpp"
#include "Display/Vulkan/VulkanPresentSemaphores.hpp"
#include "Display/Swapchain.hpp"
#include "Display/Vulkan/VulkanQueueTransfer.hpp"
#include "Display/Vulkan/VulkanSurface.hpp"
#include "Draw/Vulkan/VulkanDrawObjects.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/LowLatency/Vulkan/VulkanLowLatency.hpp"
#include "Effects/SMAA/Vulkan/VulkanSmaa.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Game/GameRegistry.hpp"
#include "Handlers/Handlers.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/User32/User32DisplayHooks.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#if DEVELOPMENT
#include "Mcp/McpServer.hpp"
#include "Profile/HitchRecorder.hpp"
#endif
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShadersModule.hpp"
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
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif
#include "Trace/Performance.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "UI/Vulkan/VulkanOverlay.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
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

void PostCreateDevice(VkDevice device, VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch)
{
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
}

void OnDeviceDestroyed(VkDevice device)
{
   HandleOnDeviceDestroyed<Api::Vulkan>(
      device,
      [device] {
         Effects::LowLatency::Vulkan::ReleaseDeviceObjects(device);
         if (const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device))
            Effects::FG::Vulkan::Suspend(*dispatch);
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
}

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

bool WaitForSwapchain(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout_ns)
{
   return UI::Vulkan::WaitForWork(device, swapchain, timeout_ns) && Display::Swapchain::Vulkan::WaitForMirror(device, swapchain, timeout_ns) &&
      Display::Swapchain::Vulkan::WaitForTransfer(device, swapchain, timeout_ns);
}

void ReleaseOutput()
{
   if (!Display::Swapchain::Vulkan::HasSwapchains())
      System::Display::UpdateHdr10PlusGaming(nullptr, false);
}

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
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
