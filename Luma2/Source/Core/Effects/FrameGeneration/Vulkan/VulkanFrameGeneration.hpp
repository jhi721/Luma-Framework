#pragma once

#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "Display/Vulkan/VulkanSwapchain.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Resources/Resources.hpp"

// Frame generation on Vulkan. An SDK owns the real swapchain, below Luma's mirror: once a device is made for a provider, the swapchain functions
// of its DeviceDispatch go through here, to the SDK for its swapchain and to the driver for the others. The provider is picked at the device's
// creation, which has to ask for its queues and features.
namespace Luma {
namespace Effects {
namespace FG {
namespace Vulkan {
class Provider;

struct DevicePlan
{
   DevicePlan();
   DevicePlan(DevicePlan&&) noexcept;
   DevicePlan& operator=(DevicePlan&&) noexcept;
   ~DevicePlan();

   std::unique_ptr<Provider> provider;
   Hooks::Vulkan::DeviceAdditions additions;
};

// In vkCreateDevice, before the driver's: the providers that may run on the device, best first. Empty when frame generation is off, or with the
// reasons logged. None of their SDKs is loaded yet.
std::vector<DevicePlan> PlanDevice(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance, const VkDeviceCreateInfo& game);
// Of a plan whose turn has come, as the next ones may not be needed: loads its provider's SDK and finds the additions. False, with the reason logged,
// when it can't run.
bool Prepare(DevicePlan& plan, VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance);
// Then: why its provider can't run on the device after all, empty when it can
std::string FindObstacle(Provider& provider, VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance);
// Why the picked provider doesn't run: logged, and shown until a device is made for one
void ReportUnavailable(const Provider& provider, std::string_view reason);
// The device was made with the plan's additions. Before the game gets it.
void OnCreateDevice(VkDevice device, DevicePlan plan, std::span<const Hooks::Vulkan::AddedQueues> queues);
// Whether the device was made for a provider, from Game::Events::on_init_device on. False for a device Luma doesn't know.
bool HasProvider(VkDevice device);
// While the device lives, after Suspend and once its mirrors are gone
void OnDestroyDevice(const Hooks::Vulkan::DeviceDispatch& dispatch);

// ---- Swapchain ----

// The provider's, from Luma's request for the real one. Null, with a log, when it can't: the driver's is created then.
VkSwapchainKHR CreateSwapchain(const Hooks::Vulkan::DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& info, HWND window);
bool OwnsSwapchain(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain);
// The layout in which the swapchain's images are presented
VkImageLayout GetPresentLayout(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain);
// Generation off and the provider's work done, before Luma's things on its swapchain go. Nothing without one.
void Suspend(const Hooks::Vulkan::DeviceDispatch& dispatch);
// The game replaces its swapchain (oldSwapchain), and no SDK makes one next to its own: the provider's is destroyed, after Suspend. `game_images`
// live until the game destroys the handle.
void Retire(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain, std::shared_ptr<const void> game_images);
bool IsRetired(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain);
// The game destroys a retired one. False when it isn't: the driver can give a new swapchain the same handle, the first call is the old one's.
bool ForgetRetired(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain);

// ---- Present ----

// Whether the present of these swapchains ends a frame of the game's. One of another window beside the provider's swapchain doesn't, on whichever
// thread it is: the frame's inputs, camera and time are for the provider's.
bool EndsFrame(const Hooks::Vulkan::DeviceDispatch& dispatch, std::span<const VkSwapchainKHR> swapchains);
// Presenting thread, at every present, before the frame advances: the frame's camera and tagged inputs, when the provider's swapchain is among them.
// The rest is around the dispatch's present.
void UpdateAtPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, std::span<const VkSwapchainKHR> swapchains);
// The game's thread, before its submission and what Luma adds to it: until the provider has read the inputs of the last present on the queue, which the
// submission can write. The queue itself can't wait: DLSS-G submits its signal later, and NVIDIA's driver holds up DLSS-G's recording for up to 50 ms
// while the GPU is stopped by a wait for it.
void WaitBeforeSubmit(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue);
// ---- While DLSS-G generates ----

// WaitBeforeWrites takes WaitBeforeSubmit's place, on every queue
bool WaitsForWrites(const Hooks::Vulkan::DeviceDispatch& dispatch);
// Only when one of the command buffers may write the inputs. Those of a present that isn't over yet count too. UpdateAtPresent waits at the latest:
// composition writes the UI-free one.
void WaitBeforeWrites(const Hooks::Vulkan::DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers);
#if DEVELOPMENT
// At each submission of the game's, before its wait: the first one after a present is where the next frame's work begins
void OnGameSubmit(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue);
#endif
// The driver's vkSetLatencySleepModeNV for Streamline, which isn't told that its low latency stays off, without a limit that vkLatencySleepNV would still
// wait for. Without such a call the driver sleeps, as Streamline wants, and WaitBeforeSubmit waits.
VkResult SetDriverSleepMode(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain, const VkLatencySleepModeInfoNV* info);
// The UI-free image ("fg_hudless") the game's module drew this frame, in the size of the game's: composed like it, for SetComposedHudless. Null
// without one, or when the swapchain isn't the provider's.
Resources::Database::Vulkan::Image FindHudless(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain);
void SetComposedHudless(const Hooks::Vulkan::DeviceDispatch& dispatch, const Resources::Database::Vulkan::Image& hudless);

// The provider runs, with its own Reflex: Effects::LowLatency leaves all of the device's swapchains alone, as two sleeps in a frame add up
bool OwnsLatency(const Hooks::Vulkan::DeviceDispatch& dispatch);
// On the game's thread, for LowLatency::StartGameFrame: the provider's waits before a frame. Returns the ID it was started with, 0 without the
// provider's swapchain or where the frames have none.
uint64_t StartGameFrame(const Hooks::Vulkan::DeviceDispatch& dispatch);

struct LatencyInfo
{
   double latency_ms = 0.0; // Provider::GetLatencyMs
   double wait_ms = 0.0; // The average of the last frames, after their presents
};

// Development. Presenting thread.
LatencyInfo GetLatencyInfo(const Hooks::Vulkan::DeviceDispatch& dispatch);
// Its swapchain is D3D12's: what lowers the latency there doesn't see the game's own work (LowLatencyPolicy.hpp)
bool PresentsInD3D12(const Hooks::Vulkan::DeviceDispatch& dispatch);
} // namespace Vulkan
} // namespace FG
} // namespace Effects
} // namespace Luma
