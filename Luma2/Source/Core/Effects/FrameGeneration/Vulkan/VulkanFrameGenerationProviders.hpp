#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Resources/Resources.hpp"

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
};

struct FrameRequest
{
   Config config;
   const FrameInputs& inputs;
   uint64_t frame_id = 0;
   LowLatencyMode low_latency = LowLatencyMode::Off;
   const char* idle_reason = nullptr;
};

struct PresentResult
{
   uint32_t frames = 1;
   bool generating = true;
   std::optional<uint32_t> sdk_frames;
   std::optional<uint32_t> sdk_status;
   // A timeline semaphore: the inputs were read at the value. Null when the present's queue has.
   VkSemaphore inputs_ready = VK_NULL_HANDLE;
   uint64_t inputs_value = 0;
};

// An SDK's frame generation for one device, with one swapchain at a time. The game synchronizes its swapchain's calls, as for the driver's.
class Provider
{
public:
   virtual ~Provider() = default;

   virtual Type GetType() const = 0;
   virtual std::optional<LowLatencyType> GetLowLatency() const = 0;
   virtual const Capabilities& GetCapabilities() const = 0;
   // Of the device: a game that uses one can't have the provider. Literals. None when Prepare says no anyway.
   virtual std::span<const std::string_view> GetRefusedExtensions(const Hooks::Vulkan::InstanceDispatch& instance) const = 0;

   // Why the last BeginFrame said no, for the user. Empty when the provider has nothing to add to what the frame lacks.
   virtual std::string GetIdleReason() const { return {}; }

   // In vkCreateDevice: what the device needs, or why the provider can't run on it.
   virtual std::expected<Hooks::Vulkan::DeviceAdditions, std::string> Prepare(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance) = 0;

   // Asked last, right before the device is made for the provider: why it can't run on it, where finding out takes long. Empty when it can.
   virtual std::string FindObstacle(VkPhysicalDevice, const Hooks::Vulkan::InstanceDispatch&) { return {}; }

   // By request of the additions. The dispatch's functions are still the driver's.
   virtual void OnCreateDevice(const DeviceDispatch& dispatch, std::span<const Hooks::Vulkan::AddedQueues> queues) = 0;

   virtual std::expected<VkSwapchainKHR, std::string> CreateSwapchain(const VkSwapchainCreateInfoKHR& info, HWND window) = 0;
   virtual void DestroySwapchain() = 0;

   // That Present takes its images in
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
   // Until the next BeginFrame. Its own queues and threads are done with the inputs of the presents without a semaphore (PresentResult) then.
   virtual bool TurnOff() = 0;
};

// What NVIDIA's driver is told of a DXVK instance DLSS-G may run on, before it's made. Nothing without such a GPU. In any app whose engine is named "DXVK",
// the driver (610.88) doesn't return from one of the first presents of Streamline's pacer. `wants_nvidia`: DXVK is also told not to pass the GPU off as
// AMD's, after which games can use NVIDIA's own functions too.
std::optional<VkApplicationInfo> AdaptDxvk(const VkApplicationInfo& application, bool wants_nvidia);
void RestoreDxvk();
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
