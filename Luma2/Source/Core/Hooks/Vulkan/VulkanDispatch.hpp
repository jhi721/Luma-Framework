#pragma once

#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <Windows.h>
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include "Hooks/Vulkan/VulkanFunctions.hpp"
#include "Hooks/Vulkan/VulkanShaderSupport.hpp"

namespace Luma {
namespace Tracking {
namespace Vulkan {
struct Objects;

namespace Splits {
struct DeviceState;
} // namespace Splits
} // namespace Vulkan
} // namespace Tracking

namespace Resources {
namespace Database {
namespace Vulkan {
struct DeviceState;
} // namespace Vulkan
} // namespace Database

namespace CBufferReadback {
namespace Vulkan {
struct DeviceState;
} // namespace Vulkan
} // namespace CBufferReadback

namespace Samplers {
namespace Vulkan {
struct DeviceState;
} // namespace Vulkan
} // namespace Samplers

namespace Upgrade {
namespace Vulkan {
struct DeviceState;

namespace Live {
struct DeviceState;
}
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources

namespace Shaders {
namespace Variants {
namespace Vulkan {
struct DeviceState;

namespace ShaderObjects {
struct DeviceState;
} // namespace ShaderObjects
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders

namespace Draw {
namespace Vulkan {
struct DeviceState;
} // namespace Vulkan
} // namespace Draw

namespace Effects {
namespace SR {
namespace Vulkan {
struct DeviceState;
} // namespace Vulkan
} // namespace SR

namespace FG {
namespace Vulkan {
struct DeviceState;
} // namespace Vulkan
} // namespace FG

namespace MotionVectors {
namespace Vulkan {
struct State;
} // namespace Vulkan
} // namespace MotionVectors
} // namespace Effects

namespace Validation {
namespace Vulkan {
namespace Progress {
struct DeviceState;
} // namespace Progress
} // namespace Vulkan
} // namespace Validation

namespace Hooks {
namespace Vulkan {
// Vulkan loader dispatch key: the first pointer-sized word of every dispatchable handle
inline const void* GetDispatchKey(const void* handle)
{
   return handle ? *reinterpret_cast<void* const*>(handle) : nullptr;
}

struct GraphicsQueueUse;

struct InstanceDispatch
{
   VkInstance instance = VK_NULL_HANDLE;
   uint32_t api_version = VK_API_VERSION_1_0; // The one it was created with
   bool is_dxvk = false; // As its application info says
   uint32_t engine_version = 0; // And it: DXVK's own version, with is_dxvk
   bool is_dxvk_untold = false; // The driver was told of another engine (AdaptApplication)
   bool asked_for_nvidia = false; // DXVK, by Luma or the user, not to hide the NVIDIA GPU: DLSS-G was picked by name then
   PFN_vkGetInstanceProcAddr get_instance_proc_addr = nullptr;
   PFN_vkDestroyInstance destroy_instance = nullptr;
   PFN_vkCreateWin32SurfaceKHR create_win32_surface = nullptr;
   PFN_vkDestroySurfaceKHR destroy_surface = nullptr;
   PFN_vkGetPhysicalDeviceProperties get_physical_device_properties = nullptr;
   PFN_vkGetPhysicalDeviceFeatures get_physical_device_features = nullptr;
   PFN_vkGetPhysicalDeviceFormatProperties get_physical_device_format_properties = nullptr;
   PFN_vkGetPhysicalDeviceQueueFamilyProperties get_physical_device_queue_family_properties = nullptr;
   PFN_vkGetPhysicalDeviceMemoryProperties get_physical_device_memory_properties = nullptr;
   PFN_vkGetPhysicalDeviceFeatures2 get_physical_device_features2 = nullptr; // Null on a 1.0 instance
   PFN_vkEnumerateDeviceExtensionProperties enumerate_device_extension_properties = nullptr;
   PFN_vkGetPhysicalDeviceImageFormatProperties get_physical_device_image_format_properties = nullptr;
   PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR get_physical_device_surface_capabilities = nullptr;
   // These two of VK_KHR_get_surface_capabilities2
   PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR get_physical_device_surface_capabilities2 = nullptr;
   PFN_vkGetPhysicalDeviceSurfaceFormats2KHR get_physical_device_surface_formats2 = nullptr;
   PFN_vkGetPhysicalDeviceSurfaceFormatsKHR get_physical_device_surface_formats = nullptr;
   PFN_vkGetPhysicalDeviceSurfacePresentModesKHR get_physical_device_surface_present_modes = nullptr;
   PFN_vkGetPhysicalDeviceSurfaceSupportKHR get_physical_device_surface_support = nullptr;
   PFN_vkGetPhysicalDeviceWin32PresentationSupportKHR get_physical_device_win32_presentation_support = nullptr;

   // Empty when they can't be read
   std::vector<VkQueueFamilyProperties> GetQueueFamilies(VkPhysicalDevice physical_device) const
   {
      if (!get_physical_device_queue_family_properties)
         return {};
      uint32_t count = 0;
      get_physical_device_queue_family_properties(physical_device, &count, nullptr);
      std::vector<VkQueueFamilyProperties> families(count);
      get_physical_device_queue_family_properties(physical_device, &count, families.data());
      return families;
   }
};

struct DescriptorModels
{
   bool pushes_with_buffers = false; // Push descriptors where the game uses descriptor buffers
   bool heaps = false;
   uint32_t max_push_descriptors = 0;
   uint32_t max_push_data = 0; // Of the heaps' push data
   VkPhysicalDeviceDescriptorHeapPropertiesEXT heap_properties = {}; // Zero without heaps
};

// What the upscalers, Reflex and frame generation need, if the device was created with it (VulkanUpscalerFeatures.hpp)
enum class UpscalerFeature : uint8_t
{
   BufferDeviceAddress,
   MutableDescriptorType,
   Int8,
   Float16,
   IntegerDotProduct,
   ScalarBlockLayout,
   TimelineSemaphore,
   PresentId,
   Storage16,
   Storage8,
   SubgroupExtendedTypes,
   MemoryModel,
   MemoryModelDeviceScope,
   PartiallyBound,
   StorageBufferNonUniformIndexing,
   SeparateDepthStencilLayouts,
   SubgroupSizeControl,
   FullSubgroups,
   DemoteToHelperInvocation,
   Maintenance4,
   DerivativeGroupLinear,
   CooperativeMatrix,
   Float8,
   Float8CooperativeMatrix,
   Synchronization2,
   PrivateData,
   DescriptorIndexing,
   Count,
};

using UpscalerFeatures = std::bitset<size_t(UpscalerFeature::Count)>;

struct DeviceCreation
{
   std::vector<uint32_t> queue_families; // Those with graphics or compute the game has queues of
   std::vector<uint32_t> compute_families; // Of them, those without graphics
   std::vector<uint32_t> other_families; // Those with neither, which the game may still present from
   bool sampler_anisotropy = false;
   bool sample_rate_shading = false;
   bool device_group = false; // Of several cards
   bool pixel_shader_writes = false; // To storage buffers and images
   // Storage images whose shader doesn't name their format: HLSL's
   bool storage_read_without_format = false;
   bool storage_write_without_format = false;

   std::vector<std::string> extensions;
   UpscalerFeatures upscaler_features;
   bool game_present_ids = false; // The game itself turned on the IDs of its presents
   bool low_latency = false; // VK_NV_low_latency2 with the features it needs
   bool present_scaling = false; // VK_EXT_swapchain_maintenance1 with its feature
   UpscalerFeatures supported_features; // Those the card has, on or not: FSR chooses its shaders by them
   bool shader_int16 = false;
   bool replaces_address_extension = false; // VK_KHR_buffer_device_address is on in place of the game's VK_EXT_buffer_device_address
   DescriptorModels descriptors;
   ShaderSupport shaders;

   bool HasGraphics() const { return queue_families.size() > compute_families.size(); }

   bool HasStorageWithoutFormat() const { return storage_read_without_format && storage_write_without_format; }

   bool Has(UpscalerFeature feature) const { return upscaler_features[size_t(feature)]; }
};

struct DeviceDispatch
{
   VkDevice device = VK_NULL_HANDLE;
   std::atomic<bool> is_complete = false; // While it's made or destroyed, other threads may find members missing
   VkPhysicalDevice physical_device = VK_NULL_HANDLE;
   VkInstance instance = VK_NULL_HANDLE;
   bool is_amd_driver = false; // IsAmdDriver's
   mutable std::atomic<bool> is_lost = false; // A call told so (Validation::Vulkan::ReportDeviceLost)
   PFN_vkGetInstanceProcAddr get_instance_proc_addr = nullptr;
   PFN_vkGetDeviceProcAddr get_device_proc_addr = nullptr;
   PFN_vkDestroyDevice destroy_device = nullptr;
   PFN_vkGetDeviceQueue get_device_queue = nullptr;
   PFN_vkGetDeviceQueue2 get_device_queue2 = nullptr;
   PFN_vkCreateSwapchainKHR create_swapchain = nullptr;
   PFN_vkDestroySwapchainKHR destroy_swapchain = nullptr;
   PFN_vkGetSwapchainImagesKHR get_swapchain_images = nullptr;
   PFN_vkQueuePresentKHR queue_present = nullptr;
   PFN_vkDeviceWaitIdle device_wait_idle = nullptr;
   PFN_vkAcquireNextImageKHR acquire_next_image = nullptr;
   PFN_vkAcquireNextImage2KHR acquire_next_image2 = nullptr;
   uint32_t graphics_queue_family = UINT32_MAX;
   VkQueue graphics_queue = VK_NULL_HANDLE;
   // With a queue without graphics besides it, frame generation or XeSS, see VulkanQueues.hpp
   std::shared_ptr<GraphicsQueueUse> graphics_queue_use;
   DeviceCreation creation;
   DeviceFunctions functions;
   PFN_vkSetDeviceLoaderData set_loader_data = nullptr; // Of a layer
   // A layer's next one: the one in `functions` sets the loader's data too
   PFN_vkAllocateCommandBuffers allocate_command_buffers = nullptr;
   // The next ones with `replaces_address_extension`: those in `functions` rename the shaders' extension
   PFN_vkCreateShaderModule create_shader_module = nullptr;
   PFN_vkGetShaderModuleCreateInfoIdentifierEXT get_shader_module_identifier = nullptr;
   PFN_vkCreateShadersEXT create_shaders = nullptr;

   // ---- Set before the game gets the device ----

   // The game's objects and command buffers, null when nothing reads them (Tracking::Vulkan::IsNeeded)
   std::shared_ptr<Tracking::Vulkan::Objects> objects;
   // Split command buffers, null when the game's module doesn't ask for them. `functions` then record on their parts.
   std::shared_ptr<Tracking::Vulkan::Splits::DeviceState> splits;
   // Of the report of a lost device, null without Validation::WantsDred. `functions` then write the GPU's progress too.
   std::shared_ptr<Validation::Vulkan::Progress::DeviceState> progress;
   // The upgraded images and what follows them, null when nothing is upgraded
   std::shared_ptr<Resources::Upgrade::Vulkan::DeviceState> upgrades;
   // The images made again when the settings change, null when nothing is upgraded
   std::shared_ptr<Resources::Upgrade::Vulkan::Live::DeviceState> live_upgrades;
   // The pipelines in place of the game's (replaced shaders, upgraded targets), null when nothing can be replaced
   std::shared_ptr<Shaders::Variants::Vulkan::DeviceState> variants;

   // Those of the shaders bound without a pipeline, null without VK_EXT_shader_object
   std::shared_ptr<Shaders::Variants::Vulkan::ShaderObjects::DeviceState> shader_objects;
   // Luma's textures, its passes' pipelines and its copies of the game's samplers, null when nothing uses them
   std::shared_ptr<Resources::Database::Vulkan::DeviceState> textures;
   std::shared_ptr<Draw::Vulkan::DeviceState> draw;
   std::shared_ptr<Resources::Samplers::Vulkan::DeviceState> samplers;
   // The copies of the game's buffers for the CPU, null when nothing makes any
   std::shared_ptr<Resources::CBufferReadback::Vulkan::DeviceState> readbacks;
   // Super resolution's providers, null when the game's module doesn't use them
   std::shared_ptr<Effects::SR::Vulkan::DeviceState> upscalers;
   // Frame generation's provider, null unless the device was made for one
   std::shared_ptr<Effects::FG::Vulkan::DeviceState> frame_generation;
   // Motion vectors from the game's draws, null unless its module asks for them. Set before the game gets the device.
   std::shared_ptr<Effects::MotionVectors::Vulkan::State> motion_vectors;

   std::vector<VkImage> GetSwapchainImages(VkSwapchainKHR swapchain) const
   {
      uint32_t count = 0;
      get_swapchain_images(device, swapchain, &count, nullptr);
      std::vector<VkImage> images(count);
      get_swapchain_images(device, swapchain, &count, images.data());
      return images;
   }
};

void RegisterInstance(VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa, uint32_t api_version, const VkApplicationInfo* application);
void UnregisterInstance(VkInstance instance);
std::shared_ptr<InstanceDispatch> FindInstance(const void* dispatchable_handle);
// AMD's own driver or AMDVLK, which shares much with it. Not Mesa's.
bool IsAmdDriver(VkPhysicalDevice physical_device);

void RegisterDevice(VkDevice device, VkPhysicalDevice physical_device, VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa,
   PFN_vkGetDeviceProcAddr next_gdpa, uint32_t graphics_queue_family, DeviceCreation creation = {});
// For the command buffers Luma allocates as a layer. Before the game gets the device.
void SetLoaderDataSetter(VkDevice device, PFN_vkSetDeviceLoaderData setter);
void UnregisterDevice(VkDevice device);
std::shared_ptr<DeviceDispatch> FindDevice(const void* dispatchable_handle);
// This thread's last device, found without a lock. Valid until the thread's next call.
const DeviceDispatch* FindDeviceCached(const void* dispatchable_handle);
// Changes when a device comes or goes
uint64_t GetDeviceGeneration();
// Luma's own have a family too, but aren't the game's graphics queue
void RecordQueueFamily(VkQueue queue, uint32_t family);
void RecordDeviceQueue(VkDevice device, uint32_t queue_family_index, VkQueue queue);
uint32_t FindQueueFamily(VkQueue queue);

void RegisterSurface(VkSurfaceKHR surface, HWND hwnd);
void UnregisterSurface(VkSurfaceKHR surface);
HWND FindSurfaceWindow(VkSurfaceKHR surface);
// Of the newest surface alive
HWND GetLastSurfaceWindow();

uint32_t GetDeviceCount();
// The complete ones, for the dev tools
std::vector<std::shared_ptr<DeviceDispatch>> GetDevices();
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
