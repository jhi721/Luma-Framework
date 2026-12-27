#include "Hooks/Vulkan/VulkanDispatch.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Hooks/Vulkan/VulkanQueues.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
std::shared_mutex instance_mutex;
std::unordered_map<const void*, std::shared_ptr<InstanceDispatch>> instances;

std::shared_mutex device_mutex;
// Never destroyed: a game can exit with its device alive, and the driver is gone by then
auto& devices = *new std::unordered_map<const void*, std::shared_ptr<DeviceDispatch>>;
// Changes with `devices`: the threads' cached one is found again
std::atomic<uint64_t> device_generation = 1;

std::shared_mutex surface_mutex;
std::vector<std::pair<VkSurfaceKHR, HWND>> surfaces; // The newest last

std::shared_mutex queue_mutex;
std::unordered_map<VkQueue, uint32_t> queue_families;

VkResult VKAPI_CALL AllocateLayerCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* command_buffers)
{
   const DeviceDispatch* dispatch = FindDeviceCached(device);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   const VkResult result = dispatch->allocate_command_buffers(device, info, command_buffers);
   for (uint32_t i = 0; result == VK_SUCCESS && i < info->commandBufferCount; i++)
      dispatch->set_loader_data(device, command_buffers[i]);
   return result;
}
} // namespace

void RegisterInstance(VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa, uint32_t api_version, const VkApplicationInfo* application)
{
   if (!instance || !next_gipa)
      return;
   auto dispatch = std::make_shared<InstanceDispatch>();
   const auto load = [&]<typename Fn>(Fn& function, const char* name) { function = reinterpret_cast<Fn>(next_gipa(instance, name)); };
   dispatch->instance = instance;
   dispatch->api_version = api_version;
   dispatch->is_dxvk = application && application->pEngineName && std::string_view(application->pEngineName) == "DXVK";
   dispatch->engine_version = application ? application->engineVersion : 0;
   dispatch->get_instance_proc_addr = next_gipa;
   load(dispatch->destroy_instance, "vkDestroyInstance");
   load(dispatch->create_win32_surface, "vkCreateWin32SurfaceKHR");
   load(dispatch->destroy_surface, "vkDestroySurfaceKHR");
   load(dispatch->get_physical_device_properties, "vkGetPhysicalDeviceProperties");
   load(dispatch->get_physical_device_features, "vkGetPhysicalDeviceFeatures");
   load(dispatch->get_physical_device_format_properties, "vkGetPhysicalDeviceFormatProperties");
   load(dispatch->get_physical_device_queue_family_properties, "vkGetPhysicalDeviceQueueFamilyProperties");
   load(dispatch->get_physical_device_memory_properties, "vkGetPhysicalDeviceMemoryProperties");
   if (api_version >= VK_API_VERSION_1_1)
      load(dispatch->get_physical_device_features2, "vkGetPhysicalDeviceFeatures2");
   load(dispatch->enumerate_device_extension_properties, "vkEnumerateDeviceExtensionProperties");
   load(dispatch->get_physical_device_image_format_properties, "vkGetPhysicalDeviceImageFormatProperties");
   load(dispatch->get_physical_device_surface_capabilities, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
   load(dispatch->get_physical_device_surface_capabilities2, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
   load(dispatch->get_physical_device_surface_formats2, "vkGetPhysicalDeviceSurfaceFormats2KHR");
   load(dispatch->get_physical_device_surface_formats, "vkGetPhysicalDeviceSurfaceFormatsKHR");
   load(dispatch->get_physical_device_surface_present_modes, "vkGetPhysicalDeviceSurfacePresentModesKHR");
   load(dispatch->get_physical_device_surface_support, "vkGetPhysicalDeviceSurfaceSupportKHR");
   load(dispatch->get_physical_device_win32_presentation_support, "vkGetPhysicalDeviceWin32PresentationSupportKHR");
   std::unique_lock lock(instance_mutex);
   instances[GetDispatchKey(instance)] = std::move(dispatch);
}

void UnregisterInstance(VkInstance instance)
{
   if (!instance)
      return;
   std::unique_lock lock(instance_mutex);
   instances.erase(GetDispatchKey(instance));
}

std::shared_ptr<InstanceDispatch> FindInstance(const void* dispatchable_handle)
{
   const void* key = GetDispatchKey(dispatchable_handle);
   if (!key)
      return nullptr;
   std::shared_lock lock(instance_mutex);
   const auto it = instances.find(key);
   return it != instances.end() ? it->second : nullptr;
}

bool IsAmdDriver(VkPhysicalDevice physical_device)
{
   const std::shared_ptr<InstanceDispatch> instance = FindInstance(physical_device);
   if (!instance || !instance->get_instance_proc_addr)
      return false;
   VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
   VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
   // The loader has it for an instance of Vulkan 1.0 too, where it can't be called
   const auto get_properties = instance->api_version >= VK_API_VERSION_1_1
      ? reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(instance->get_instance_proc_addr(instance->instance, "vkGetPhysicalDeviceProperties2"))
      : nullptr;
   if (get_properties)
      get_properties(physical_device, &properties);
   if (driver.driverID != 0 || !instance->get_physical_device_properties)
      return driver.driverID == VK_DRIVER_ID_AMD_PROPRIETARY || driver.driverID == VK_DRIVER_ID_AMD_OPEN_SOURCE;
   // When the driver doesn't tell, the card does: on Windows AMD's cards have AMD's own driver
   constexpr uint32_t VENDOR_ID_AMD = 0x1002;
   VkPhysicalDeviceProperties card = {};
   instance->get_physical_device_properties(physical_device, &card);
   return card.vendorID == VENDOR_ID_AMD;
}

void RegisterDevice(VkDevice device, VkPhysicalDevice physical_device, VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa,
   PFN_vkGetDeviceProcAddr next_gdpa, uint32_t graphics_queue_family, DeviceCreation creation)
{
   if (!device || !next_gdpa)
      return;
   auto dispatch = std::make_shared<DeviceDispatch>();
   const auto load = [&]<typename Fn>(Fn& function, const std::string& name) { function = reinterpret_cast<Fn>(next_gdpa(device, name.c_str())); };
   const auto load_promoted = [&](auto& function, const std::string& name) {
      for (const char* suffix : {"", "KHR", "EXT", "AMD"})
      {
         if (!function)
            load(function, name + suffix);
      }
   };
   dispatch->device = device;
   dispatch->physical_device = physical_device;
   dispatch->instance = instance;
   dispatch->is_amd_driver = IsAmdDriver(physical_device);
   dispatch->get_instance_proc_addr = next_gipa;
   dispatch->get_device_proc_addr = next_gdpa;
   load(dispatch->destroy_device, "vkDestroyDevice");
   load(dispatch->get_device_queue, "vkGetDeviceQueue");
   load(dispatch->get_device_queue2, "vkGetDeviceQueue2");
   load(dispatch->create_swapchain, "vkCreateSwapchainKHR");
   load(dispatch->destroy_swapchain, "vkDestroySwapchainKHR");
   load(dispatch->get_swapchain_images, "vkGetSwapchainImagesKHR");
   load(dispatch->queue_present, "vkQueuePresentKHR");
   load(dispatch->device_wait_idle, "vkDeviceWaitIdle");
   load(dispatch->acquire_next_image, "vkAcquireNextImageKHR");
   load(dispatch->acquire_next_image2, "vkAcquireNextImage2KHR");
   dispatch->graphics_queue_family = graphics_queue_family;
   dispatch->creation = std::move(creation);
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
   constexpr bool HAS_XESS = true;
#else
   constexpr bool HAS_XESS = false;
#endif
   if (HAS_XESS || (dispatch->creation.HasGraphics() && !(dispatch->creation.compute_families.empty() && dispatch->creation.other_families.empty())))
      dispatch->graphics_queue_use = std::make_shared<GraphicsQueueUse>();
#define LUMA_LOAD_OWN(name) load_promoted(dispatch->functions.name, "vk" #name);
#define LUMA_LOAD_HOOKED(group, name) LUMA_LOAD_OWN(name)
   LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_LOAD_HOOKED)
   LUMA_VULKAN_OWN_FUNCTIONS(LUMA_LOAD_OWN)
#undef LUMA_LOAD_HOOKED
#undef LUMA_LOAD_OWN

   std::unique_lock lock(device_mutex);
   devices.insert_or_assign(GetDispatchKey(device), std::move(dispatch));
   device_generation.fetch_add(1, std::memory_order_release);
}

void SetLoaderDataSetter(VkDevice device, PFN_vkSetDeviceLoaderData setter)
{
   const std::shared_ptr<DeviceDispatch> dispatch = FindDevice(device);
   if (!dispatch || !setter)
      return;
   dispatch->set_loader_data = setter;
   dispatch->allocate_command_buffers = std::exchange(dispatch->functions.AllocateCommandBuffers, &AllocateLayerCommandBuffers);
}

void UnregisterDevice(VkDevice device)
{
   if (!device)
      return;
   std::unique_lock lock(device_mutex);
   device_generation.fetch_add(1, std::memory_order_release);
   devices.erase(GetDispatchKey(device));
}

std::shared_ptr<DeviceDispatch> FindDevice(const void* dispatchable_handle)
{
   const void* key = GetDispatchKey(dispatchable_handle);
   if (!key)
      return nullptr;
   std::shared_lock lock(device_mutex);
   const auto it = devices.find(key);
   return it != devices.end() ? it->second : nullptr;
}

uint64_t GetDeviceGeneration()
{
   return device_generation.load(std::memory_order_acquire);
}

const DeviceDispatch* FindDeviceCached(const void* dispatchable_handle)
{
   struct Cached
   {
      const void* key = nullptr;
      uint64_t generation = 0;
      const DeviceDispatch* dispatch = nullptr;
   };

   thread_local Cached cached; // Every call comes here: without a destructor it's read without a check that it was made
   const void* key = GetDispatchKey(dispatchable_handle);
   const uint64_t generation = device_generation.load(std::memory_order_acquire);
   if (cached.key != key || cached.generation != generation)
   {
      thread_local std::shared_ptr<DeviceDispatch> kept;
      kept = FindDevice(dispatchable_handle);
      cached = {key, generation, kept.get()};
   }
   return cached.dispatch;
}

void RecordQueueFamily(VkQueue queue, uint32_t family)
{
   if (!queue)
      return;
   std::unique_lock lock(queue_mutex);
   queue_families[queue] = family;
}

void RecordDeviceQueue(VkDevice device, uint32_t queue_family_index, VkQueue queue)
{
   if (!device || !queue)
      return;
   RecordQueueFamily(queue, queue_family_index);
   std::unique_lock lock(device_mutex);
   const auto it = devices.find(GetDispatchKey(device));
   if (it == devices.end())
      return;
   if (queue_family_index == it->second->graphics_queue_family && it->second->graphics_queue == VK_NULL_HANDLE)
      it->second->graphics_queue = queue;
}

uint32_t FindQueueFamily(VkQueue queue)
{
   if (!queue)
      return UINT32_MAX;
   std::shared_lock lock(queue_mutex);
   const auto it = queue_families.find(queue);
   return it != queue_families.end() ? it->second : UINT32_MAX;
}

void RegisterSurface(VkSurfaceKHR surface, HWND hwnd)
{
   if (surface == VK_NULL_HANDLE || !hwnd)
      return;
   std::unique_lock lock(surface_mutex);
   std::erase_if(surfaces, [&](const auto& other) { return other.first == surface; });
   surfaces.emplace_back(surface, hwnd);
}

void UnregisterSurface(VkSurfaceKHR surface)
{
   if (surface == VK_NULL_HANDLE)
      return;
   std::unique_lock lock(surface_mutex);
   std::erase_if(surfaces, [&](const auto& other) { return other.first == surface; });
}

HWND FindSurfaceWindow(VkSurfaceKHR surface)
{
   if (surface == VK_NULL_HANDLE)
      return nullptr;
   std::shared_lock lock(surface_mutex);
   const auto it = std::ranges::find(surfaces, surface, &std::pair<VkSurfaceKHR, HWND>::first);
   return it != surfaces.end() ? it->second : nullptr;
}

HWND GetLastSurfaceWindow()
{
   std::shared_lock lock(surface_mutex);
   return surfaces.empty() ? nullptr : surfaces.back().second;
}

uint32_t GetDeviceCount()
{
   std::shared_lock lock(device_mutex);
   return uint32_t(devices.size());
}

std::vector<std::shared_ptr<DeviceDispatch>> GetDevices()
{
   std::shared_lock lock(device_mutex);
   std::vector<std::shared_ptr<DeviceDispatch>> found;
   for (const auto& [key, dispatch] : devices)
   {
      if (dispatch->is_complete.load(std::memory_order_acquire))
         found.push_back(dispatch);
   }
   return found;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
