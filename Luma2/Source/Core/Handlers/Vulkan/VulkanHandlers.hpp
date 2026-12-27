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

// Of VulkanHooks.cpp: instances, surfaces, devices, swapchains and presents. CreateInstance, OnInstanceDestroyed, PreDestroySurfaceKHR, CreateDevice, OnDeviceDestroyed and
// DestroySwapchainKHR are called inside a Hooks::Scope::Guard, the others not.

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

// With what Luma needs added, or as the game asked if the driver refuses that. `create` is the next vkCreateInstance, which makes `instance`. `is_layer`: the loader calls Luma as
// one. The next layer answers for itself alone (the validation layer: no extensions, VK_ERROR_LAYER_NOT_PRESENT), only `loader_gipa` for the drivers.
CreatedInstance CreateInstance(const VkInstanceCreateInfo& asked, const VkInstance* instance, bool is_layer, PFN_vkGetInstanceProcAddr next_gipa, PFN_vkGetInstanceProcAddr loader_gipa,
   const std::function<VkResult(const VkInstanceCreateInfo& info)>& create);
// Called once the instance is registered
void PostCreateInstance(VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa, const CreatedInstance& created);
void OnInstanceDestroyed(VkInstance instance);

// `query` is the next function, with the last two parameters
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

// With what Luma and a provider of frame generation need, then without the provider, then as the game asked. `create` is the next vkCreateDevice.
CreatedDevice CreateDevice(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch, const VkDeviceCreateInfo& game,
   const std::function<VkResult(const VkDeviceCreateInfo& info)>& create);
// Called once the device is registered. `created.creation` isn't set.
void PostCreateDevice(VkDevice device, VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch* instance_dispatch, const VkDeviceCreateInfo& game, CreatedDevice&& created);
void OnDeviceDestroyed(const Hooks::Vulkan::DeviceDispatch& dispatch);
// `function` returned VK_ERROR_DEVICE_LOST. Only the calls hooked for this alone (ReportsLostDevice) use it, submits and presents report it by themselves.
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

// True keeps the call from the driver. As on DXGI: a swapchain Luma presents to keeps Luma's own, which describes what it presents.
bool PreSetHdrMetadataEXT(VkDevice device, VkSwapchainKHR swapchain);
bool PreAcquireFullScreenExclusiveModeEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkSwapchainKHR swapchain);
bool PreReleaseFullScreenExclusiveModeEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkSwapchainKHR swapchain);

// For the calls of VK_NV_low_latency2 that aren't Luma's
void OnGameLatencyCall();

// ---- Present ----

// Gets every call, like QueueSubmit
VkResult QueuePresentKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, bool from_game, VkQueue queue, const VkPresentInfoKHR* present_info);

// Around the present that comes out below ReShade's layer, inside the one PrePresent was for: the overlay and the end of Luma's present work, which
// PrePresent left for it. `present` is what the next layer gets. Nothing for another present.
class PresentBelowReShade
{
public:
   PresentBelowReShade(VkQueue queue, VkPresentInfoKHR& present);
   PresentBelowReShade(const PresentBelowReShade&) = delete;
   PresentBelowReShade& operator=(const PresentBelowReShade&) = delete;

private:
   VkSemaphore semaphore = VK_NULL_HANDLE;
};
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
