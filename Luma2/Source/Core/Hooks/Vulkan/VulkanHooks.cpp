#include "Hooks/HookManager.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <intrin.h>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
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

#include "Handlers/Vulkan/VulkanFeatureHandlers.hpp"
#include "Handlers/Vulkan/VulkanHandlers.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/User32/User32DisplayHooks.hpp"
#include "Hooks/Vulkan/VulkanAddressExtension.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanFeatureHooks.hpp"
#include "Log/Log.hpp"
#include "Startup.hpp"

namespace Luma {
namespace Hooks {
namespace {
using Vulkan::DeviceDispatch;
using Vulkan::InstanceDispatch;

std::atomic<bool> installed = false;
std::atomic<bool> layer_active = false;
std::atomic<bool> watches_provider_calls = false;

PFN_vkGetInstanceProcAddr original_get_instance_proc_addr = nullptr;
PFN_vkGetDeviceProcAddr original_get_device_proc_addr = nullptr;
PFN_vkCreateInstance original_create_instance = nullptr;
PFN_vkDestroyInstance original_destroy_instance = nullptr;
PFN_vkCreateWin32SurfaceKHR original_create_win32_surface = nullptr;
PFN_vkDestroySurfaceKHR original_destroy_surface = nullptr;
PFN_vkGetPhysicalDeviceSurfaceFormatsKHR original_get_surface_formats = nullptr;
PFN_vkGetPhysicalDeviceSurfaceFormats2KHR original_get_surface_formats2 = nullptr;
PFN_vkCreateDevice original_create_device = nullptr;
PFN_vkDestroyDevice original_destroy_device = nullptr;

// Of the loader, null when it isn't calling a layer
template <typename Info>
Info* FindLoaderInfo(const void* chain, VkStructureType type, VkLayerFunction function)
{
   for (auto* info = static_cast<const Info*>(chain); info; info = static_cast<const Info*>(info->pNext))
   {
      if (info->sType == type && info->function == function)
         return const_cast<Info*>(info);
   }
   return nullptr;
}

VkLayerDeviceCreateInfo* FindLoaderInfo(const VkDeviceCreateInfo* create_info, VkLayerFunction function)
{
   return FindLoaderInfo<VkLayerDeviceCreateInfo>(create_info ? create_info->pNext : nullptr, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, function);
}

uint32_t FindGraphicsQueueFamily(const InstanceDispatch* instance_dispatch, VkPhysicalDevice physical_device, const VkDeviceCreateInfo& create_info)
{
   const std::vector<VkQueueFamilyProperties> families = (instance_dispatch ? instance_dispatch->GetQueueFamilies(physical_device) : std::vector<VkQueueFamilyProperties>());
   if (families.empty() || create_info.queueCreateInfoCount == 0)
      return 0;
   for (const VkDeviceQueueCreateInfo& queues : std::span(create_info.pQueueCreateInfos, create_info.queueCreateInfoCount))
   {
      if (queues.queueFamilyIndex < families.size() && (families[queues.queueFamilyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0)
         return queues.queueFamilyIndex;
   }
   return create_info.pQueueCreateInfos[0].queueFamilyIndex;
}

PFN_vkVoidFunction VKAPI_CALL DetourGetInstanceProcAddr(VkInstance instance, const char* name);
PFN_vkVoidFunction VKAPI_CALL DetourGetDeviceProcAddr(VkDevice device, const char* name);

// Wine's exports, and some of the Khronos loader's, are these functions: Luma's calls would come back to the detours
PFN_vkVoidFunction VKAPI_CALL GetUnhookedDeviceProcAddr(VkDevice device, const char* name)
{
   return reinterpret_cast<PFN_vkVoidFunction>(GetOriginal(reinterpret_cast<void*>(original_get_device_proc_addr(device, name))));
}

PFN_vkVoidFunction VKAPI_CALL GetUnhookedInstanceProcAddr(VkInstance instance, const char* name)
{
   return reinterpret_cast<PFN_vkVoidFunction>(GetOriginal(reinterpret_cast<void*>(original_get_instance_proc_addr(instance, name))));
}

PFN_vkGetDeviceProcAddr GetLoaderDeviceProcAddr()
{
   return original_get_device_proc_addr ? &GetUnhookedDeviceProcAddr : nullptr;
}

PFN_vkGetInstanceProcAddr GetLoaderInstanceProcAddr()
{
   return original_get_instance_proc_addr ? &GetUnhookedInstanceProcAddr : nullptr;
}

// False for what Luma or a driver makes for itself: AMD's makes a D3D11 device in vkCreateSwapchainKHR, Vulkan on DXVK.
// Ask before entering a scope.
bool IsFollowed()
{
   return Vulkan::IsLayer() || (!Scope::IsActive() && !Handlers::Vulkan::IsCreatingSwapchain());
}

VkResult VKAPI_CALL DetourCreateInstance(const VkInstanceCreateInfo* create_info, const VkAllocationCallbacks* allocator, VkInstance* instance)
{
   auto* const link_info = FindLoaderInfo<VkLayerInstanceCreateInfo>(create_info ? create_info->pNext : nullptr, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, VK_LAYER_LINK_INFO);
   PFN_vkGetInstanceProcAddr next_gipa = GetLoaderInstanceProcAddr();
   PFN_vkCreateInstance next_create = original_create_instance;
   const bool is_layer = link_info && link_info->u.pLayerInfo;
   if (is_layer)
   {
      next_gipa = link_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
      next_create = reinterpret_cast<PFN_vkCreateInstance>(next_gipa ? next_gipa(VK_NULL_HANDLE, "vkCreateInstance") : nullptr);
   }
   if (!next_create)
      return VK_ERROR_INITIALIZATION_FAILED;
   if (!is_layer && (!create_info || !IsFollowed() || Vulkan::IsLayer()))
      return next_create(create_info, allocator, instance);

   VkResult result = VK_ERROR_INITIALIZATION_FAILED;
   uint32_t api_version = VK_API_VERSION_1_0;
   {
      Scope::Guard scope;
      // Set again for every try: the layers below moved it
      VkLayerInstanceLink* const next_layer = (is_layer ? link_info->u.pLayerInfo->pNext : nullptr);
      const auto create = [&](const VkInstanceCreateInfo& info) {
         if (is_layer)
            link_info->u.pLayerInfo = next_layer;
         return next_create(&info, allocator, instance);
      };
      const PFN_vkGetInstanceProcAddr loader_gipa = (is_layer && original_get_instance_proc_addr ? original_get_instance_proc_addr : next_gipa);
      result = Handlers::Vulkan::CreateInstance(*create_info, instance, is_layer, next_gipa, loader_gipa, &api_version, create);
   }
   // The loader can find Luma's layer during the hook's call, and the layer registers the instance
   if (result == VK_SUCCESS && instance && *instance && (is_layer || !Vulkan::IsLayer()))
   {
      Vulkan::RegisterInstance(*instance, next_gipa, api_version);
      Handlers::Vulkan::PostCreateInstance(*instance, next_gipa);
      Log::Info("Vulkan: instance {} created ({})", static_cast<void*>(*instance), is_layer ? "layer" : "hook");
   }
   return result;
}

// A layer's next function, null for a handle it doesn't know. Else the loader's.
template <typename Dispatch, typename Fn>
Fn GetNext(const Dispatch* dispatch, Fn Dispatch::* function, Fn original)
{
   if (!Vulkan::IsLayer())
      return original;
   return dispatch ? dispatch->*function : nullptr;
}

void VKAPI_CALL DetourDestroyInstance(VkInstance instance, const VkAllocationCallbacks* allocator)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(instance);
   const PFN_vkDestroyInstance next = GetNext(dispatch.get(), &InstanceDispatch::destroy_instance, original_destroy_instance);
   const bool followed = IsFollowed();
   Scope::Guard scope;
   if (followed)
   {
      Vulkan::UnregisterInstance(instance);
      Handlers::Vulkan::OnInstanceDestroyed(instance);
   }
   if (next)
      next(instance, allocator);
}

VkResult VKAPI_CALL DetourCreateWin32SurfaceKHR(VkInstance instance, const VkWin32SurfaceCreateInfoKHR* create_info,
   const VkAllocationCallbacks* allocator, VkSurfaceKHR* surface)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(instance);
   const PFN_vkCreateWin32SurfaceKHR next = GetNext(dispatch.get(), &InstanceDispatch::create_win32_surface, original_create_win32_surface);
   if (!next)
      return VK_ERROR_EXTENSION_NOT_PRESENT;
   const bool followed = IsFollowed();
   Scope::Guard scope;
   const VkResult result = next(instance, create_info, allocator, surface);
   if (followed && result == VK_SUCCESS && surface && create_info)
      Vulkan::RegisterSurface(*surface, create_info->hwnd);
   return result;
}

void VKAPI_CALL DetourDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks* allocator)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(instance);
   const PFN_vkDestroySurfaceKHR next = GetNext(dispatch.get(), &InstanceDispatch::destroy_surface, original_destroy_surface);
   if (IsFollowed())
      Vulkan::UnregisterSurface(surface);
   Scope::Guard scope;
   if (Handlers::Vulkan::PreDestroySurfaceKHR(surface))
      return;
   if (next)
      next(instance, surface, allocator);
}

VkResult VKAPI_CALL DetourGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physical_device, VkSurfaceKHR surface, uint32_t* count, VkSurfaceFormatKHR* formats)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(physical_device);
   const PFN_vkGetPhysicalDeviceSurfaceFormatsKHR next = GetNext(dispatch.get(), &InstanceDispatch::get_physical_device_surface_formats, original_get_surface_formats);
   if (!next)
      return VK_ERROR_SURFACE_LOST_KHR;
   // The game's alone: not Luma, nor what presents below it
   if (!IsFollowed() || Vulkan::IsProviderCall(_ReturnAddress()))
      return next(physical_device, surface, count, formats);
   return Handlers::Vulkan::GetPhysicalDeviceSurfaceFormatsKHR(count, formats, [&](uint32_t* all, VkSurfaceFormatKHR* found) { return next(physical_device, surface, all, found); });
}

VkResult VKAPI_CALL DetourGetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice physical_device, const VkPhysicalDeviceSurfaceInfo2KHR* surface, uint32_t* count,
   VkSurfaceFormat2KHR* formats)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(physical_device);
   PFN_vkGetPhysicalDeviceSurfaceFormats2KHR next = GetNext(dispatch.get(), &InstanceDispatch::get_physical_device_surface_formats2, original_get_surface_formats2);
   if (!next && dispatch)
      next = dispatch->get_physical_device_surface_formats2; // Not every loader exports it
   if (!next)
      return VK_ERROR_SURFACE_LOST_KHR;
   if (!IsFollowed() || Vulkan::IsProviderCall(_ReturnAddress()))
      return next(physical_device, surface, count, formats);
   return Handlers::Vulkan::GetPhysicalDeviceSurfaceFormats2KHR(count, formats, [&](uint32_t* all, VkSurfaceFormat2KHR* found) { return next(physical_device, surface, all, found); });
}

VkResult VKAPI_CALL DetourCreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo* create_info,
   const VkAllocationCallbacks* allocator, VkDevice* device)
{
   const std::shared_ptr<InstanceDispatch> instance_dispatch = Vulkan::FindInstance(physical_device);
   const VkInstance instance = instance_dispatch ? instance_dispatch->instance : VK_NULL_HANDLE;
   VkLayerDeviceCreateInfo* const link_info = FindLoaderInfo(create_info, VK_LAYER_LINK_INFO);
   PFN_vkGetInstanceProcAddr next_gipa = instance_dispatch ? instance_dispatch->get_instance_proc_addr : GetLoaderInstanceProcAddr();
   PFN_vkGetDeviceProcAddr next_gdpa = GetLoaderDeviceProcAddr();
   PFN_vkCreateDevice next_create = original_create_device;
   const bool is_layer = link_info && link_info->u.pLayerInfo;
   if (is_layer)
   {
      next_gipa = link_info->u.pLayerInfo->pfnNextGetInstanceProcAddr;
      next_gdpa = link_info->u.pLayerInfo->pfnNextGetDeviceProcAddr;
      next_create = reinterpret_cast<PFN_vkCreateDevice>(next_gipa ? next_gipa(instance, "vkCreateDevice") : nullptr);
   }
   if (!next_create)
      return VK_ERROR_INITIALIZATION_FAILED;
   if (!is_layer && (!create_info || !IsFollowed() || Vulkan::IsLayer()))
      return next_create(physical_device, create_info, allocator, device);

   Handlers::Vulkan::CreatedDevice created;
   {
      Scope::Guard scope;
      VkLayerDeviceLink* const next_layer = (is_layer ? link_info->u.pLayerInfo->pNext : nullptr);
      created = Handlers::Vulkan::CreateDevice(physical_device, instance_dispatch.get(), *create_info, [&](const VkDeviceCreateInfo& info) {
         // Of this chain: the requirements may have copied it
         if (is_layer)
            FindLoaderInfo(&info, VK_LAYER_LINK_INFO)->u.pLayerInfo = next_layer;
         return next_create(physical_device, &info, allocator, device);
      });
   }
   if (created.result != VK_SUCCESS || !device || !*device)
      return created.result;
   if (!next_gdpa && next_gipa)
      next_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(next_gipa(instance, "vkGetDeviceProcAddr"));
   Vulkan::RegisterDevice(*device, physical_device, instance, next_gipa, next_gdpa, FindGraphicsQueueFamily(instance_dispatch.get(), physical_device, *create_info),
      std::move(created.creation));
   Vulkan::RenameShaderExtensions(*device);
   // Makes a dispatchable handle that the layer asked for itself usable by the layers below
   if (const auto* const callback = FindLoaderInfo(create_info, VK_LOADER_DATA_CALLBACK); callback && is_layer)
      Vulkan::SetLoaderDataSetter(*device, callback->u.pfnSetDeviceLoaderData);
   Handlers::Vulkan::PostCreateDevice(*device, physical_device, instance_dispatch.get(), *create_info, std::move(created));
   if (const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(*device))
      dispatch->is_complete.store(true, std::memory_order_release);
   return VK_SUCCESS;
}

void VKAPI_CALL DetourDestroyDevice(VkDevice device, const VkAllocationCallbacks* allocator)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   const PFN_vkDestroyDevice next = GetNext(dispatch.get(), &DeviceDispatch::destroy_device, original_destroy_device);
   const bool followed = IsFollowed();
   Scope::Guard scope;
   if (followed && dispatch)
   {
      dispatch->is_complete = false;
      Handlers::Vulkan::OnDeviceDestroyed(*dispatch);
      Vulkan::UnregisterDevice(device);
   }
   if (next)
      next(device, allocator);
}

void VKAPI_CALL DetourGetDeviceQueue(VkDevice device, uint32_t queue_family_index, uint32_t queue_index, VkQueue* queue)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->get_device_queue)
      return;
   Scope::Guard scope;
   dispatch->get_device_queue(device, queue_family_index, queue_index, queue);
   if (queue && *queue)
      Vulkan::RecordDeviceQueue(device, queue_family_index, *queue);
}

void VKAPI_CALL DetourGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* queue_info, VkQueue* queue)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->get_device_queue2)
      return;
   Scope::Guard scope;
   dispatch->get_device_queue2(device, queue_info, queue);
   if (queue && *queue && queue_info)
      Vulkan::RecordDeviceQueue(device, queue_info->queueFamilyIndex, *queue);
}

VkResult VKAPI_CALL DetourCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* create_info,
   const VkAllocationCallbacks* allocator, VkSwapchainKHR* swapchain)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->create_swapchain)
      return VK_ERROR_EXTENSION_NOT_PRESENT;
   // Frame generation's own, below Luma's
   if (Handlers::Vulkan::IsCreatingSwapchain())
      return dispatch->create_swapchain(device, create_info, allocator, swapchain);
   return Handlers::Vulkan::CreateSwapchainKHR(*dispatch, device, *create_info, allocator, swapchain);
}

VkResult VKAPI_CALL DetourGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->get_swapchain_images)
      return VK_ERROR_DEVICE_LOST;
   if (Scope::IsActive())
      return dispatch->get_swapchain_images(device, swapchain, count, images);
   return Handlers::Vulkan::GetSwapchainImagesKHR(*dispatch, device, swapchain, count, images);
}

void VKAPI_CALL DetourDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->destroy_swapchain)
      return;
   Scope::Guard scope;
   Handlers::Vulkan::DestroySwapchainKHR(*dispatch, device, swapchain, allocator);
}

VkResult VKAPI_CALL DetourAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   return dispatch && dispatch->acquire_next_image ? dispatch->acquire_next_image(device, swapchain, timeout, semaphore, fence, index) : VK_ERROR_DEVICE_LOST;
}

VkResult VKAPI_CALL DetourAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* info, uint32_t* index)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   return dispatch && dispatch->acquire_next_image2 ? dispatch->acquire_next_image2(device, info, index) : VK_ERROR_DEVICE_LOST;
}

VkResult VKAPI_CALL DetourDeviceWaitIdle(VkDevice device)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   return dispatch && dispatch->device_wait_idle ? dispatch->device_wait_idle(device) : VK_ERROR_DEVICE_LOST;
}

void VKAPI_CALL DetourSetHdrMetadataEXT(VkDevice device, uint32_t count, const VkSwapchainKHR* swapchains, const VkHdrMetadataEXT* metadata)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   if (!dispatch || !dispatch->functions.SetHdrMetadataEXT)
      return;
   for (uint32_t i = 0; i < count; i++)
   {
      if (Scope::IsActive() || !Handlers::Vulkan::PreSetHdrMetadataEXT(device, swapchains[i]))
         dispatch->functions.SetHdrMetadataEXT(device, 1, &swapchains[i], &metadata[i]);
   }
}

VkResult VKAPI_CALL DetourAcquireFullScreenExclusiveModeEXT(VkDevice device, VkSwapchainKHR swapchain)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   if (!dispatch || !dispatch->functions.AcquireFullScreenExclusiveModeEXT)
      return VK_ERROR_DEVICE_LOST;
   if (!Scope::IsActive() && Handlers::Vulkan::PreAcquireFullScreenExclusiveModeEXT(*dispatch, device, swapchain))
      return VK_SUCCESS;
   return dispatch->functions.AcquireFullScreenExclusiveModeEXT(device, swapchain);
}

VkResult VKAPI_CALL DetourReleaseFullScreenExclusiveModeEXT(VkDevice device, VkSwapchainKHR swapchain)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   if (!dispatch || !dispatch->functions.ReleaseFullScreenExclusiveModeEXT)
      return VK_ERROR_DEVICE_LOST;
   if (!Scope::IsActive() && Handlers::Vulkan::PreReleaseFullScreenExclusiveModeEXT(*dispatch, swapchain))
      return VK_SUCCESS;
   return dispatch->functions.ReleaseFullScreenExclusiveModeEXT(device, swapchain);
}

// For the report alone (Handlers::Vulkan::ReportsLostDevice): a game often waits for the lost frame before it submits
VkResult VKAPI_CALL DetourWaitForFences(VkDevice device, uint32_t count, const VkFence* fences, VkBool32 all, uint64_t timeout)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   const VkResult result = dispatch && dispatch->functions.WaitForFences ? dispatch->functions.WaitForFences(device, count, fences, all, timeout) : VK_ERROR_DEVICE_LOST;
   if (dispatch && result == VK_ERROR_DEVICE_LOST)
      Handlers::Vulkan::OnDeviceLost(*dispatch, "vkWaitForFences");
   return result;
}

VkResult VKAPI_CALL DetourGetFenceStatus(VkDevice device, VkFence fence)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   const VkResult result = dispatch && dispatch->functions.GetFenceStatus ? dispatch->functions.GetFenceStatus(device, fence) : VK_ERROR_DEVICE_LOST;
   if (dispatch && result == VK_ERROR_DEVICE_LOST)
      Handlers::Vulkan::OnDeviceLost(*dispatch, "vkGetFenceStatus");
   return result;
}

// The same: the report names the objects as the game does
VkResult VKAPI_CALL DetourSetDebugUtilsObjectNameEXT(VkDevice device, const VkDebugUtilsObjectNameInfoEXT* info)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   if (!dispatch || !dispatch->functions.SetDebugUtilsObjectNameEXT)
      return VK_SUCCESS; // It changes nothing the game sees
   Handlers::Vulkan::PreSetDebugUtilsObjectNameEXT(*info);
   return dispatch->functions.SetDebugUtilsObjectNameEXT(device, info);
}

VkResult VKAPI_CALL DetourQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* present_info)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(queue);
   if (!dispatch || !dispatch->queue_present)
      return VK_ERROR_DEVICE_LOST;
   return Handlers::Vulkan::QueuePresentKHR(*dispatch, !Scope::IsActive(), queue, present_info);
}

// VK_NV_low_latency2's calls of the game or a tool, passed on. Luma's own go straight to the driver.
const DeviceDispatch& FindLatencyDevice(VkDevice device, const void* caller)
{
   if (!Scope::IsActive() && !Scope::IsIgnoredCaller(caller))
      Handlers::Vulkan::OnGameLatencyCall();
   return *Vulkan::FindDeviceCached(device);
}

VkResult VKAPI_CALL DetourSetLatencySleepModeNV(VkDevice device, VkSwapchainKHR swapchain, const VkLatencySleepModeInfoNV* info)
{
   return FindLatencyDevice(device, _ReturnAddress()).functions.SetLatencySleepModeNV(device, swapchain, info);
}

VkResult VKAPI_CALL DetourLatencySleepNV(VkDevice device, VkSwapchainKHR swapchain, const VkLatencySleepInfoNV* info)
{
   return FindLatencyDevice(device, _ReturnAddress()).functions.LatencySleepNV(device, swapchain, info);
}

void VKAPI_CALL DetourSetLatencyMarkerNV(VkDevice device, VkSwapchainKHR swapchain, const VkSetLatencyMarkerInfoNV* info)
{
   FindLatencyDevice(device, _ReturnAddress()).functions.SetLatencyMarkerNV(device, swapchain, info);
}

VkResult VKAPI_CALL DetourProviderSetLatencySleepModeNV(VkDevice device, VkSwapchainKHR swapchain, const VkLatencySleepModeInfoNV* info)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   return dispatch ? Handlers::Vulkan::SetProviderLatencySleepModeNV(*dispatch, swapchain, info) : VK_ERROR_DEVICE_LOST;
}

// The one function that Luma's Streamline doesn't get from the loader. Its Reflex asks the loader's vkGetDeviceProcAddr for it, from sl.common.dll,
// in slSetVulkanInfo.
PFN_vkVoidFunction LookupProviderDetour(VkDevice device, const char* name, const void* caller)
{
   if (!name || std::string_view(name) != "vkSetLatencySleepModeNV")
      return nullptr;
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   HMODULE module = nullptr;
   const bool is_streamline = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<const wchar_t*>(caller), &module) &&
      module == GetModuleHandleW(L"sl.common.dll");
   if (!is_streamline || !dispatch || !dispatch->follows_fg_inputs || !dispatch->functions.SetLatencySleepModeNV)
      return nullptr;
   return reinterpret_cast<PFN_vkVoidFunction>(&DetourProviderSetLatencySleepModeNV);
}

#define LUMA_DETOUR(function)  \
   if (name == "vk" #function) \
      return reinterpret_cast<PFN_vkVoidFunction>(&Detour##function);

PFN_vkVoidFunction LookupDeviceDetour(std::string_view name)
{
   LUMA_DETOUR(GetDeviceProcAddr)
   LUMA_DETOUR(DestroyDevice)
   LUMA_DETOUR(GetDeviceQueue)
   LUMA_DETOUR(GetDeviceQueue2)
   LUMA_DETOUR(CreateSwapchainKHR)
   LUMA_DETOUR(DestroySwapchainKHR)
   LUMA_DETOUR(GetSwapchainImagesKHR)
   LUMA_DETOUR(QueuePresentKHR)
   LUMA_DETOUR(SetHdrMetadataEXT)
   LUMA_DETOUR(AcquireFullScreenExclusiveModeEXT)
   LUMA_DETOUR(ReleaseFullScreenExclusiveModeEXT)
   LUMA_DETOUR(SetLatencySleepModeNV)
   LUMA_DETOUR(LatencySleepNV)
   LUMA_DETOUR(SetLatencyMarkerNV)
   if (Handlers::Vulkan::ReportsLostDevice())
   {
      LUMA_DETOUR(WaitForFences)
      LUMA_DETOUR(GetFenceStatus)
      LUMA_DETOUR(SetDebugUtilsObjectNameEXT)
   }
   return Vulkan::LookupFeatureDetour(name);
}

// Of a swapchain that frame generation has: vkGetDeviceProcAddr gives the other devices the driver's
PFN_vkVoidFunction LookupFrameGenerationDetour(std::string_view name)
{
   LUMA_DETOUR(AcquireNextImageKHR)
   LUMA_DETOUR(AcquireNextImage2KHR)
   LUMA_DETOUR(DeviceWaitIdle)
   return nullptr;
}

PFN_vkVoidFunction LookupInstanceDetour(std::string_view name)
{
   LUMA_DETOUR(GetInstanceProcAddr)
   LUMA_DETOUR(CreateInstance)
   LUMA_DETOUR(DestroyInstance)
   LUMA_DETOUR(CreateWin32SurfaceKHR)
   LUMA_DETOUR(DestroySurfaceKHR)
   LUMA_DETOUR(GetPhysicalDeviceSurfaceFormatsKHR)
   LUMA_DETOUR(GetPhysicalDeviceSurfaceFormats2KHR)
   LUMA_DETOUR(CreateDevice)
   // What it returns is for all the devices of the instance, with frame generation or without
   if (PFN_vkVoidFunction detour = Handlers::Vulkan::UsesFrameGeneration() ? LookupFrameGenerationDetour(name) : nullptr)
      return detour;
   return LookupDeviceDetour(name);
}

#undef LUMA_DETOUR

PFN_vkVoidFunction VKAPI_CALL DetourGetDeviceProcAddr(VkDevice device, const char* name)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   PFN_vkGetDeviceProcAddr next = dispatch && dispatch->get_device_proc_addr ? dispatch->get_device_proc_addr : GetLoaderDeviceProcAddr();
   if (!name)
      return nullptr;
   // Null for a device made inside Luma's work or a driver's (IsFollowed): the detours couldn't pass its calls on
   PFN_vkVoidFunction detour = dispatch ? LookupDeviceDetour(name) : nullptr;
   if (dispatch && dispatch->frame_generation && !detour)
      detour = LookupFrameGenerationDetour(name);
   if (dispatch && dispatch->creation.replaces_address_extension)
   {
      if (!detour)
         detour = Vulkan::LookupAddressDetour(name);
      // The driver has it by the name of the extension that is on. The structures are the same.
      if (std::string_view(name) == "vkGetBufferDeviceAddressEXT")
         name = "vkGetBufferDeviceAddressKHR";
   }
   // Only return extension detours if the underlying driver actually supports the extension
   if (detour)
      return !next || next(device, name) ? detour : nullptr;
   Vulkan::ReportUnfollowed(name);
   return next ? next(device, name) : nullptr;
}

PFN_vkVoidFunction VKAPI_CALL DetourGetInstanceProcAddr(VkInstance instance, const char* name)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(instance);
   PFN_vkGetInstanceProcAddr next = dispatch && dispatch->get_instance_proc_addr ? dispatch->get_instance_proc_addr : GetLoaderInstanceProcAddr();
   if (!name)
      return nullptr;
   // A layer is asked by the loader alone, for its table of the instance's functions
   const bool followed = instance == VK_NULL_HANDLE || (dispatch && (Vulkan::IsLayer() || !Scope::IsActive()));
   PFN_vkVoidFunction detour = followed ? LookupInstanceDetour(name) : nullptr;
   // For the instance's devices of both kinds: the driver's own is behind it on the others. The loader has none of them without an instance.
   if (!detour && followed && dispatch && Vulkan::CanReplaceAddressExtension())
      detour = Vulkan::LookupAddressDetour(name);
   if (detour)
      return instance == VK_NULL_HANDLE || !next || next(instance, name) ? detour : nullptr;
   Vulkan::ReportUnfollowed(name);
   return next ? next(instance, name) : nullptr;
}

// The loader's exports. With Luma in its chain the game must get the loader's own functions: they make its handles.
PFN_vkVoidFunction VKAPI_CALL DetourExportedGetDeviceProcAddr(VkDevice device, const char* name)
{
   if (const void* caller = _ReturnAddress(); !Vulkan::IsLayer() && Vulkan::IsProviderCall(caller))
   {
      if (const PFN_vkVoidFunction detour = LookupProviderDetour(device, name, caller))
         return detour;
   }
   return Vulkan::IsLayer() || Vulkan::IsProviderCall(_ReturnAddress()) ? original_get_device_proc_addr(device, name) : DetourGetDeviceProcAddr(device, name);
}

PFN_vkVoidFunction VKAPI_CALL DetourExportedGetInstanceProcAddr(VkInstance instance, const char* name)
{
   return Vulkan::IsLayer() || Vulkan::IsProviderCall(_ReturnAddress()) ? original_get_instance_proc_addr(instance, name) : DetourGetInstanceProcAddr(instance, name);
}

// The same for what the loader and the layers above Luma's have to do themselves
template <auto& ORIGINAL, auto Detour, typename Function = decltype(Detour)>
struct ExportedDetour;

template <auto& ORIGINAL, auto Detour, typename Return, typename... Arguments>
struct ExportedDetour<ORIGINAL, Detour, Return(VKAPI_PTR*)(Arguments...)>
{
   static Return VKAPI_CALL Call(Arguments... arguments) { return Vulkan::IsLayer() ? ORIGINAL(arguments...) : Detour(arguments...); }
};

// With Luma in its chain, the loader passes on its own handle of the device: the next layer doesn't know the game's
VkResult VKAPI_CALL DetourExportedGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physical_device, VkSurfaceKHR surface, uint32_t* count, VkSurfaceFormatKHR* formats)
{
   return Vulkan::IsLayer() || Vulkan::IsProviderCall(_ReturnAddress()) ? original_get_surface_formats(physical_device, surface, count, formats)
                                                                        : DetourGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, count, formats);
}

VkResult VKAPI_CALL DetourExportedGetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice physical_device, const VkPhysicalDeviceSurfaceInfo2KHR* surface, uint32_t* count,
   VkSurfaceFormat2KHR* formats)
{
   return Vulkan::IsLayer() || Vulkan::IsProviderCall(_ReturnAddress()) ? original_get_surface_formats2(physical_device, surface, count, formats)
                                                                        : DetourGetPhysicalDeviceSurfaceFormats2KHR(physical_device, surface, count, formats);
}
} // namespace

void InstallVulkan(const Vulkan::Functions& functions)
{
   Vulkan::SetFeatureFunctions(functions);
   if (installed.exchange(true))
      return;
   const Hook hooks[] = {
      ExportHook(Vulkan::MODULE, "vkGetInstanceProcAddr", &DetourExportedGetInstanceProcAddr, original_get_instance_proc_addr),
      ExportHook(Vulkan::MODULE, "vkGetDeviceProcAddr", &DetourExportedGetDeviceProcAddr, original_get_device_proc_addr),
      ExportHook(Vulkan::MODULE, "vkCreateInstance", &DetourCreateInstance, original_create_instance),
      ExportHook(Vulkan::MODULE, "vkDestroyInstance", &ExportedDetour<original_destroy_instance, &DetourDestroyInstance>::Call, original_destroy_instance),
      ExportHook(Vulkan::MODULE, "vkCreateWin32SurfaceKHR", &ExportedDetour<original_create_win32_surface, &DetourCreateWin32SurfaceKHR>::Call, original_create_win32_surface),
      ExportHook(Vulkan::MODULE, "vkDestroySurfaceKHR", &ExportedDetour<original_destroy_surface, &DetourDestroySurfaceKHR>::Call, original_destroy_surface),
      ExportHook(Vulkan::MODULE, "vkGetPhysicalDeviceSurfaceFormatsKHR", &DetourExportedGetPhysicalDeviceSurfaceFormatsKHR, original_get_surface_formats),
      ExportHook(Vulkan::MODULE, "vkCreateDevice", &DetourCreateDevice, original_create_device),
      ExportHook(Vulkan::MODULE, "vkDestroyDevice", &ExportedDetour<original_destroy_device, &DetourDestroyDevice>::Call, original_destroy_device),
      Vulkan::DeviceExportHook<&DetourGetDeviceQueue>("vkGetDeviceQueue"),
      Vulkan::DeviceExportHook<&DetourGetDeviceQueue2>("vkGetDeviceQueue2"),
      Vulkan::DeviceExportHook<&DetourCreateSwapchainKHR>("vkCreateSwapchainKHR"),
      Vulkan::DeviceExportHook<&DetourDestroySwapchainKHR>("vkDestroySwapchainKHR"),
      Vulkan::DeviceExportHook<&DetourGetSwapchainImagesKHR>("vkGetSwapchainImagesKHR"),
      Vulkan::DeviceExportHook<&DetourQueuePresentKHR>("vkQueuePresentKHR"),
   };
   Declare(hooks);
   Hook formats2 = ExportHook(Vulkan::MODULE, "vkGetPhysicalDeviceSurfaceFormats2KHR", &DetourExportedGetPhysicalDeviceSurfaceFormats2KHR, original_get_surface_formats2);
   formats2.optional = true;
   Declare({&formats2, 1});
   DisplaySettings::User32::Install();
   if (Handlers::Vulkan::ReportsLostDevice())
   {
      const Hook lost_device_hooks[] = {
         Vulkan::DeviceExportHook<&DetourWaitForFences>("vkWaitForFences"),
         Vulkan::DeviceExportHook<&DetourGetFenceStatus>("vkGetFenceStatus"),
      };
      Declare(lost_device_hooks);
   }
   if (Handlers::Vulkan::UsesFrameGeneration())
   {
      const Hook frame_generation_hooks[] = {
         Vulkan::DeviceExportHook<&DetourAcquireNextImageKHR>("vkAcquireNextImageKHR"),
         Vulkan::DeviceExportHook<&DetourAcquireNextImage2KHR>("vkAcquireNextImage2KHR"),
         Vulkan::DeviceExportHook<&DetourDeviceWaitIdle>("vkDeviceWaitIdle"),
      };
      Declare(frame_generation_hooks);
   }
   Declare(Vulkan::GetFeatureExportHooks());
}

bool Vulkan::IsLayer()
{
   return layer_active.load(std::memory_order_acquire);
}

void Vulkan::WatchProviderCalls()
{
   watches_provider_calls.store(true, std::memory_order_release);
}

bool Vulkan::IsProviderCall(const void* caller)
{
   return watches_provider_calls.load(std::memory_order_acquire) && Scope::IsIgnoredCaller(caller);
}

uint32_t GetVulkanDeviceCount()
{
   return Vulkan::GetDeviceCount();
}
} // namespace Hooks
} // namespace Luma

extern "C"
{
   __declspec(dllexport) PFN_vkVoidFunction VKAPI_CALL LumaVulkan_GetInstanceProcAddr(VkInstance instance, const char* name)
   {
      Luma::Startup::Initialize();
      return Luma::Hooks::DetourGetInstanceProcAddr(instance, name);
   }

   __declspec(dllexport) PFN_vkVoidFunction VKAPI_CALL LumaVulkan_GetDeviceProcAddr(VkDevice device, const char* name)
   {
      Luma::Startup::Initialize();
      return Luma::Hooks::DetourGetDeviceProcAddr(device, name);
   }

   __declspec(dllexport) VkResult VKAPI_CALL LumaVulkan_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* version_struct)
   {
      if (!version_struct || version_struct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT)
         return VK_ERROR_INITIALIZATION_FAILED;
      Luma::Startup::Initialize();
      Luma::Hooks::layer_active.store(true, std::memory_order_release);
      version_struct->loaderLayerInterfaceVersion = std::min(version_struct->loaderLayerInterfaceVersion, 2u);
      version_struct->pfnGetInstanceProcAddr = &LumaVulkan_GetInstanceProcAddr;
      version_struct->pfnGetDeviceProcAddr = &LumaVulkan_GetDeviceProcAddr;
      version_struct->pfnGetPhysicalDeviceProcAddr = nullptr;
      Luma::Log::Info("Vulkan: layer negotiated (interface v{})", version_struct->loaderLayerInterfaceVersion);
      return VK_SUCCESS;
   }
}

#ifdef _WIN64
#pragma comment(linker, "/export:vkNegotiateLoaderLayerInterfaceVersion=LumaVulkan_NegotiateLoaderLayerInterfaceVersion")
#else
#pragma comment(linker, "/export:vkNegotiateLoaderLayerInterfaceVersion=_LumaVulkan_NegotiateLoaderLayerInterfaceVersion@4")
// The layer manifest's names, undecorated
#pragma comment(linker, "/export:LumaVulkan_GetInstanceProcAddr=_LumaVulkan_GetInstanceProcAddr@8")
#pragma comment(linker, "/export:LumaVulkan_GetDeviceProcAddr=_LumaVulkan_GetDeviceProcAddr@8")
#endif
