#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include <Windows.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"

// Called inside a Hooks::Scope::Guard: CreateInstance, OnInstanceDestroyed, PreDestroySurfaceKHR, CreateDevice,
// OnDeviceDestroyed and DestroySwapchainKHR. The others aren't.

namespace Luma {
namespace Handlers {
namespace Vulkan {
// ---- Instance and surface ----

struct CreatedInstance
{
   VkResult result = VK_ERROR_INITIALIZATION_FAILED;
   uint32_t api_version = VK_API_VERSION_1_0; // The instance has it
   std::optional<Effects::FG::Vulkan::AdaptedApplication> adapted; // What the driver was told instead of DXVK
};

// With what Luma needs added, or as the game asked if the driver refuses.
// `loader_gipa` answers for the drivers, `next_gipa` only for the next layer: the validation layer has no extensions.
CreatedInstance CreateInstance(const VkInstanceCreateInfo& asked, const VkInstance* instance, bool is_layer, PFN_vkGetInstanceProcAddr next_gipa, PFN_vkGetInstanceProcAddr loader_gipa,
   const std::function<VkResult(const VkInstanceCreateInfo& info)>& create);
void PostCreateInstance(VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa, const CreatedInstance& created);
void OnInstanceDestroyed(VkInstance instance);

VkResult GetPhysicalDeviceSurfaceFormatsKHR(uint32_t* count, VkSurfaceFormatKHR* formats, const std::function<VkResult(uint32_t* count, VkSurfaceFormatKHR* formats)>& query);
VkResult GetPhysicalDeviceSurfaceFormats2KHR(uint32_t* count, VkSurfaceFormat2KHR* formats, const std::function<VkResult(uint32_t* count, VkSurfaceFormat2KHR* formats)>& query);
// True when it can't be destroyed yet
bool PreDestroySurfaceKHR(VkSurfaceKHR surface);

// ---- Device ----

// The device's own, not a layer's. With VK_KHR_swapchain_mutable_format, DXVK writes its swapchain through sRGB views: linear values in an upgraded image. Without, it passes on
// what the game wrote. What frame generation can't run with is hidden too, and BindsDxvkThroughSets's.
VkResult EnumerateDeviceExtensionProperties(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance_dispatch, uint32_t* count, VkExtensionProperties* properties);

struct CreatedDevice
{
   VkResult result = VK_ERROR_INITIALIZATION_FAILED;
   Hooks::Vulkan::DeviceCreation creation;
   Effects::FG::Vulkan::DevicePlan plan; // Without a provider when the device wasn't made for one
   std::vector<Hooks::Vulkan::AddedQueues> queues;
};

// With what Luma and frame generation need, then without frame generation, then as the game asked
CreatedDevice CreateDevice(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch, const VkDeviceCreateInfo& game,
   const std::function<VkResult(const VkDeviceCreateInfo& info)>& create);
// Called once the device is registered. `created.creation` isn't set.
void PostCreateDevice(VkDevice device, VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch, const VkDeviceCreateInfo& game, CreatedDevice&& created);
void OnDeviceDestroyed(const Hooks::Vulkan::DeviceDispatch& dispatch);
// Only for the calls hooked for this alone (ReportsLostDevice): submits and presents report it by themselves
void OnDeviceLost(const Hooks::Vulkan::DeviceDispatch& dispatch, const char* function);
void PreSetDebugUtilsObjectNameEXT(const VkDebugUtilsObjectNameInfoEXT& info);

// ---- Swapchain ----

// While it's true on this thread, what is made is a driver's or frame generation's
bool IsCreatingSwapchain();
VkResult CreateSwapchainKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkSwapchainCreateInfoKHR& create_info, const VkAllocationCallbacks* allocator,
   VkSwapchainKHR* swapchain);
VkResult GetSwapchainImagesKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images);
// Now, or once the GPU is done with Luma's work for it
void DestroySwapchainKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator);

// True keeps the call from the driver: as on DXGI, a swapchain Luma presents to keeps Luma's metadata
bool PreSetHdrMetadataEXT(VkDevice device, VkSwapchainKHR swapchain);
bool PreAcquireFullScreenExclusiveModeEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkSwapchainKHR swapchain);
bool PreReleaseFullScreenExclusiveModeEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain);

void OnGameLatencyCall();

// ---- Present ----

// Gets every call, like QueueSubmit
VkResult QueuePresentKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, bool from_game, VkQueue queue, const VkPresentInfoKHR* present_info);

// Around the present below ReShade's layer: the overlay and the work PrePresent left for it. Nothing for another one.
class PresentBelowReShade
{
public:
   PresentBelowReShade(VkQueue queue, VkPresentInfoKHR& present);
   PresentBelowReShade(const PresentBelowReShade&) = delete;
   PresentBelowReShade& operator=(const PresentBelowReShade&) = delete;

private:
   VkSemaphore semaphore = VK_NULL_HANDLE;
   VkPresentIdKHR ids;
};
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
