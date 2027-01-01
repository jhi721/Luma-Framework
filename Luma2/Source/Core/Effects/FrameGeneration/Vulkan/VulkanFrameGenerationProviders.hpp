#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Resources/Resources.hpp"
#include "System/Paths.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;
using Resources::Database::Vulkan::Image;

// All in SHADER_READ_ONLY_OPTIMAL and Luma's. The coordinator keeps them until the provider has read them.
struct FrameInputs
{
   FrameConstants constants;
   Image depth;
   Image motion_vectors;
   Image hudless; // In the swapchain's size and format
   Image ui;
   Image ui_alpha; // DLSS-G's, which reads it instead of `ui`
};

struct FrameRequest
{
   Config config;
   const FrameInputs& inputs;
   uint64_t frame_id = 0;
   LowLatencyMode low_latency = LowLatencyMode::Off;
   const char* idle_reason = nullptr;
   bool renews_low_latency = false; // Sent again, though it's the same: SetDriverSleepMode changes it for the driver
};

struct PresentResult
{
   uint32_t frames = 1;
   bool generating = true;
   std::optional<uint32_t> sdk_frames;
   std::optional<uint32_t> sdk_status;
   // A timeline semaphore: the inputs were read at the value, which the present's queue waits for then. Null when the queue has read them.
   VkSemaphore inputs_ready = VK_NULL_HANDLE;
   uint64_t inputs_value = 0;
   // False when the provider couldn't tell: only a later present's value, or TurnOff, says that these were read too
   bool knows_read = true;
};

// What a provider refuses of the device's extensions (Provider::GetRefusedExtensions).
// Its real presents come later, on threads and at times of their own: what a game waits for, times or gives back would be about presents it knows nothing
// of. A present's ID alone tells nothing.
inline constexpr std::array<std::string_view, 7> LATER_PRESENTS_REFUSED_EXTENSIONS = {VK_KHR_PRESENT_WAIT_EXTENSION_NAME, "VK_KHR_present_wait2",
   VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME, "VK_KHR_swapchain_maintenance1", VK_KHR_SHARED_PRESENTABLE_IMAGE_EXTENSION_NAME,
   VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME, "VK_EXT_present_timing"};
// Its swapchain isn't the driver's: the game gets a handle that nothing else can take, and can't wait for or time presents whose ids and fences aren't
// passed on. VK_EXT_full_screen_exclusive isn't refused: games turn it on without using it, and Luma replaces the mode and answers its calls.
inline constexpr std::array<std::string_view, 12> OWN_SWAPCHAIN_REFUSED_EXTENSIONS = {VK_KHR_PRESENT_ID_EXTENSION_NAME, "VK_KHR_present_id2",
   VK_KHR_PRESENT_WAIT_EXTENSION_NAME, "VK_KHR_present_wait2", VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME, "VK_KHR_swapchain_maintenance1",
   VK_KHR_SHARED_PRESENTABLE_IMAGE_EXTENSION_NAME, VK_EXT_DISPLAY_CONTROL_EXTENSION_NAME, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME, "VK_EXT_present_timing",
   VK_AMD_DISPLAY_NATIVE_HDR_EXTENSION_NAME, VK_NV_LOW_LATENCY_2_EXTENSION_NAME};

// An SDK's frame generation for one device, with one swapchain at a time. The game synchronizes its swapchain's calls, as for the driver's.
class Provider
{
public:
   virtual ~Provider() = default;

   virtual Type GetType() const = 0;
   virtual std::optional<LowLatencyType> GetLowLatency() const = 0;
   virtual const Capabilities& GetCapabilities() const = 0;
   // Why it can't start here, whatever the device has: what is known without loading its SDK. Empty when nothing is.
   virtual std::string FindStartObstacle(uint32_t vendor_id) const = 0;
   // Of the device: a game that uses one can't have the provider. Literals.
   virtual std::span<const std::string_view> GetRefusedExtensions() const = 0;

   // Why the last BeginFrame said no, for the user. Empty when the provider has nothing to add to what the frame lacks.
   virtual std::string GetIdleReason() const { return {}; }

   // In vkCreateDevice: what the device needs, or why the provider can't run on it.
   virtual std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance) = 0;

   // Asked last, right before the device is made for the provider: why it can't run on it, where finding out takes long. Empty when it can.
   virtual std::string FindObstacle(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch&) { return {}; }

   // `queues`: one entry for each request of the additions. The dispatch's functions are still the driver's.
   virtual void OnCreateDevice(const DeviceDispatch& dispatch, std::span<const Hooks::Vulkan::AddedQueues> queues) = 0;

   virtual std::expected<VkSwapchainKHR, std::string> CreateSwapchain(const VkSwapchainCreateInfoKHR& info, HWND window) = 0;
   virtual void DestroySwapchain() = 0;

   // The layout in which Present takes the images
   virtual VkImageLayout GetPresentLayout() const { return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR; }

   virtual VkResult GetImages(uint32_t* count, VkImage* images) = 0;
   virtual VkResult Acquire(uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) = 0;

   // Asked before BeginFrame, of a graphics queue. False: the game is told that its swapchain is out of date.
   virtual bool CanPresentFrom(VkQueue) { return true; }

   // `present` has the provider's swapchain alone
   virtual VkResult Present(VkQueue queue, const VkPresentInfoKHR& present) = 0;
   virtual void SetHdrMetadata(const VkHdrMetadataEXT& metadata) = 0;
   // The game's vkDeviceWaitIdle, which the provider's own queues and threads take part in
   virtual VkResult WaitIdle() = 0;

   // Around Present. Returns whether it generates.
   virtual bool BeginFrame(const FrameRequest& frame) = 0;
   virtual PresentResult EndFrame(uint64_t frame_id) = 0;

   // What the next frame waits for before it starts: the frame rate limit, the provider's own sleep, then its simulation start. After EndFrame, or on
   // the game's thread at any time while there is a swapchain (LowLatency::StartGameFrame), but never on two threads at once.
   virtual void StartFrame(uint64_t) {}

   // Development: from a frame's start to the GPU's end by the provider's own latency reduction, 0 when it isn't known
   virtual double GetLatencyMs() const { return 0.0; }

#if DEVELOPMENT
   // The average time a frame spends in the provider's own sleep, without the frame rate limit's wait
   virtual double GetSleepMs() const { return 0.0; }
#endif

   // Until the next BeginFrame. Its own queues and threads are done with the inputs of the presents without a semaphore (PresentResult) then.
   virtual bool TurnOff() = 0;
};

// For Provider::FindStartObstacle: the library that isn't in the component's folder (System::Paths::GetRuntimeDirectory). Empty when it is.
inline std::string FindMissingLibrary(std::wstring_view component, const wchar_t* name, std::wstring_view legacy_directory = {})
{
   const std::filesystem::path library = name;
   std::error_code error;
   return std::filesystem::exists(System::Paths::GetRuntimeDirectory(component, name, legacy_directory) / library, error) ? std::string() : "no " + library.string() + " next to Luma";
}

// Why a provider can't start on what was made before it was picked
inline constexpr const char* PICKED_LATER = "it was picked after the game's start: restart the game";
std::unique_ptr<Provider> CreateDlssG();
std::unique_ptr<Provider> CreateFsrFg();
std::unique_ptr<Provider> CreateXeSSFG();
// In a 32 bit game: either of them, in the 64 bit helper
std::unique_ptr<Provider> CreateBridge(Type type);
} // namespace Vulkan
} // namespace FG
} // namespace Effects
} // namespace Luma
