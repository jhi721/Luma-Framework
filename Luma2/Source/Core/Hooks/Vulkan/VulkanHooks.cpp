#include "Hooks/HookManager.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <intrin.h>
#include <string_view>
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

#include "Compatibility/ReShade/ReShade.hpp"
#include "Compatibility/ReShade/Vulkan/VulkanReShade.hpp"
#include "Display/DisplayKeys.hpp"
#include "Display/Swapchain.hpp"
#include "Display/Vulkan/VulkanMirror.hpp"
#include "Display/Vulkan/VulkanSurface.hpp"
#include "Display/Vulkan/VulkanSwapchain.hpp"
#include "Draw/Vulkan/VulkanDrawObjects.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/LowLatency/Vulkan/VulkanLowLatency.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxSession.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Handlers/Vulkan/VulkanHandlers.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/User32/User32DisplayHooks.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanFeatureHooks.hpp"
#include "Hooks/Vulkan/VulkanLateSwapchains.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Startup.hpp"
#include "System/WindowPolicy.hpp"
#if DEVELOPMENT
#include "Trace/GpuTimer.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"
#include "Utils/Debug.hpp"
#include "Validation/Validation.hpp"
#include "Validation/Vulkan/VulkanBufferAddresses.hpp"
#include "Validation/Vulkan/VulkanProgress.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"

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

// With what Luma needs added, or as the game asked if the driver refuses that. `next_layer` is the chain link a layer passes on, null in the
// hook: every try takes it again, the layers below moved it. Returns the version the instance has through `api_version`.
VkResult CreateInstanceWithRequirements(PFN_vkCreateInstance next_create, PFN_vkGetInstanceProcAddr next_gipa, VkLayerInstanceCreateInfo* link_info,
   const VkInstanceCreateInfo* create_info, const VkAllocationCallbacks* allocator, VkInstance* instance, uint32_t* api_version)
{
   VkLayerInstanceLink* const next_layer = (link_info ? link_info->u.pLayerInfo->pNext : nullptr);
   const auto create = [&](const VkInstanceCreateInfo* info) {
      if (link_info)
         link_info->u.pLayerInfo = next_layer;
      return next_create(info, allocator, instance);
   };
   // The next layer answers for itself alone (the validation layer: no extensions, VK_ERROR_LAYER_NOT_PRESENT), only the loader for the drivers
   const Vulkan::InstanceRequirements requirements(*create_info, link_info && original_get_instance_proc_addr ? original_get_instance_proc_addr : next_gipa);
   if (link_info)
      Validation::Vulkan::ReportNoLayer();
   const VkInstanceCreateInfo& required = (requirements.Get() ? *requirements.Get() : *create_info);
   const Compatibility::ReShade::Vulkan::LayerRequest reshade(required, link_info ? nullptr : next_gipa);
   if (const Validation::Vulkan::LayerRequest validated(reshade.Get() ? *reshade.Get() : required, link_info ? nullptr : next_gipa); validated.Get())
   {
      const VkResult result = create(validated.Get());
      if (result == VK_SUCCESS)
      {
         *api_version = requirements.GetApiVersion();
         Validation::Vulkan::WatchInstance(*instance, next_gipa);
         return result;
      }
      Log::Warning("Vulkan: the instance with the debug layer failed ({}), creating it without", int(result));
   }
   if (reshade.Get())
   {
      const VkResult result = create(reshade.Get());
      if (result == VK_SUCCESS)
      {
         *api_version = requirements.GetApiVersion();
         return result;
      }
      Compatibility::ReShade::ReportNoLayer(std::format("the instance with its layer failed ({}): another ReShade is a layer already, or its ReShade.log says why", int(result)));
   }
   if (requirements.Get())
   {
      const VkResult result = create(requirements.Get());
      if (result == VK_SUCCESS)
      {
         *api_version = requirements.GetApiVersion();
         return result;
      }
      Log::Warning("Vulkan: the instance with Luma's requirements failed ({}), creating the game's", int(result));
   }
   const VkApplicationInfo* application = create_info->pApplicationInfo;
   *api_version = (application && application->apiVersion != 0 ? application->apiVersion : VK_API_VERSION_1_0);
   return create(create_info);
}

struct CreatedDevice
{
   VkResult result = VK_ERROR_INITIALIZATION_FAILED;
   Vulkan::DeviceCreation creation;
   Effects::FG::Vulkan::DevicePlan plan; // Without a provider when the device wasn't made for one
   std::vector<Vulkan::AddedQueues> queues;
};

// With what Luma and a provider of frame generation need, then without the provider, then as the game asked
CreatedDevice CreateDeviceWithRequirements(PFN_vkCreateDevice next_create, const InstanceDispatch* instance_dispatch, VkLayerDeviceCreateInfo* link_info,
   VkPhysicalDevice physical_device, const VkDeviceCreateInfo& create_info, const VkAllocationCallbacks* allocator, VkDevice* device)
{
   VkLayerDeviceLink* const next_layer = (link_info ? link_info->u.pLayerInfo->pNext : nullptr);
   const auto create = [&](const VkDeviceCreateInfo& info) {
      // Of this chain: the requirements may have copied it
      if (link_info)
         FindLoaderInfo(&info, VK_LAYER_LINK_INFO)->u.pLayerInfo = next_layer;
      CreatedDevice created = {.result = next_create(physical_device, &info, allocator, device)};
      if (created.result == VK_SUCCESS)
         created.creation = Vulkan::GetCreation(info, physical_device, instance_dispatch, create_info);
      return created;
   };
   for (Effects::FG::Vulkan::DevicePlan& plan : Effects::FG::Vulkan::PlanDevice(physical_device, instance_dispatch, create_info))
   {
      if (!Effects::FG::Vulkan::Prepare(plan, physical_device, *instance_dispatch))
         continue;
      const Vulkan::DeviceRequirements requirements(create_info, physical_device, instance_dispatch, &plan.additions);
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
      CreatedDevice created = create(requirements.Get() ? *requirements.Get() : create_info);
      if (created.result != VK_SUCCESS)
      {
         Effects::FG::Vulkan::ReportUnavailable(*plan.provider, std::format("the device with its requirements failed ({})", int(created.result)));
         continue;
      }
      created.plan = std::move(plan);
      created.queues = requirements.GetAddedQueues();
      return created;
   }
   const Vulkan::DeviceRequirements requirements(create_info, physical_device, instance_dispatch);
   if (requirements.Get())
   {
      CreatedDevice created = create(*requirements.Get());
      if (created.result == VK_SUCCESS)
         return created;
      Log::Warning("Vulkan: the device with Luma's requirements failed ({}), creating the game's", int(created.result));
   }
   return create(create_info);
}

PFN_vkVoidFunction VKAPI_CALL DetourGetInstanceProcAddr(VkInstance instance, const char* name);
PFN_vkVoidFunction VKAPI_CALL DetourGetDeviceProcAddr(VkDevice device, const char* name);

// Not in the hooks what Luma's work or a driver's makes for itself: AMD's makes a D3D11 device in vkCreateSwapchainKHR, through the system's
// dxgi.dll, which loads the game's d3d11.dll. With DXVK's that is another Vulkan instance and device, and vkCreateSwapchainKHR is called without a
// scope. Ask before a scope of its own.
bool IsFollowed()
{
   return Vulkan::IsLayer() || (!Scope::IsActive() && !Display::Swapchain::Vulkan::IsCreatingSwapchain());
}

VkResult VKAPI_CALL DetourCreateInstance(const VkInstanceCreateInfo* create_info, const VkAllocationCallbacks* allocator, VkInstance* instance)
{
   auto* const link_info = FindLoaderInfo<VkLayerInstanceCreateInfo>(create_info ? create_info->pNext : nullptr, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, VK_LAYER_LINK_INFO);
   PFN_vkGetInstanceProcAddr next_gipa = original_get_instance_proc_addr;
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
   std::optional<Effects::FG::Vulkan::AdaptedApplication> application;
   {
      Scope::Guard scope;
      // As a layer there's no frame generation
      if (create_info->pApplicationInfo)
         application = Effects::FG::Vulkan::AdaptApplication(*create_info->pApplicationInfo, !is_layer, Display::Swapchain::ManagesOutput(Display::Swapchain::GetMode()));
      VkInstanceCreateInfo used_info = *create_info;
      if (application)
         used_info.pApplicationInfo = &application->info;
      result = CreateInstanceWithRequirements(next_create, next_gipa, is_layer ? link_info : nullptr, &used_info, allocator, instance, &api_version);
   }
   // In the hook, the loader can find Luma's layer during the call, which registers the instance
   if (result == VK_SUCCESS && instance && *instance && (is_layer || !Vulkan::IsLayer()))
   {
      Vulkan::RegisterInstance(*instance, next_gipa, api_version, create_info->pApplicationInfo);
      if (const std::shared_ptr<InstanceDispatch> dispatch = application ? Vulkan::FindInstance(*instance) : nullptr)
      {
         dispatch->is_dxvk_untold = true;
         dispatch->asked_for_nvidia = application->asked_for_nvidia;
      }
      Validation::Vulkan::WatchAddresses(*instance, next_gipa);
      Log::Info("Vulkan: instance {} created ({})", static_cast<void*>(*instance), is_layer ? "layer" : "hook");
   }
   return result;
}

// Of a layer the next one's function, null for a handle it doesn't know, else the loader's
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
      Validation::Vulkan::StopWatchingInstance(instance);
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

void DestroyLateSwapchains(VkDevice device, VkSurfaceKHR surface, uint64_t timeout_ns);

void VKAPI_CALL DetourDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks* allocator)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(instance);
   const PFN_vkDestroySurfaceKHR next = GetNext(dispatch.get(), &InstanceDispatch::destroy_surface, original_destroy_surface);
   if (IsFollowed())
      Vulkan::UnregisterSurface(surface);
   Scope::Guard scope;
   DestroyLateSwapchains(VK_NULL_HANDLE, surface, 2'000'000'000);
   if (Vulkan::LateSwapchains::Has(surface))
   {
      Log::Warning("Vulkan: a surface stays, the GPU still works on a swapchain of it that the game destroyed");
      return;
   }
   if (next)
      next(instance, surface, allocator);
}

// Luma.Display.SpoofSdrDisplay, for the game alone: not Luma, nor what presents below it
bool SpoofsSurface(const void* caller)
{
   return IsFollowed() && !Vulkan::IsProviderCall(caller) && !Display::Swapchain::Vulkan::IsCreatingSwapchain() && Settings::Get(Display::Keys::SPOOF_SDR_DISPLAY);
}

VkResult VKAPI_CALL DetourGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physical_device, VkSurfaceKHR surface, uint32_t* count, VkSurfaceFormatKHR* formats)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(physical_device);
   const PFN_vkGetPhysicalDeviceSurfaceFormatsKHR next = GetNext(dispatch.get(), &InstanceDispatch::get_physical_device_surface_formats, original_get_surface_formats);
   if (!next)
      return VK_ERROR_SURFACE_LOST_KHR;
   if (!SpoofsSurface(_ReturnAddress()))
      return next(physical_device, surface, count, formats);
   return Display::Swapchain::Vulkan::GetSdrFormats([&](uint32_t* all, VkSurfaceFormatKHR* found) { return next(physical_device, surface, all, found); }, count, formats);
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
   if (!SpoofsSurface(_ReturnAddress()))
      return next(physical_device, surface, count, formats);
   return Display::Swapchain::Vulkan::GetSdrFormats([&](uint32_t* all, VkSurfaceFormat2KHR* found) { return next(physical_device, surface, all, found); }, count, formats);
}

// With VK_KHR_swapchain_mutable_format, DXVK writes its swapchain through sRGB views: linear values in an upgraded image. Without, it passes on
// what the game wrote. What frame generation can't run with is hidden too, and BindsDxvkThroughSets's.
VkResult VKAPI_CALL DetourEnumerateDeviceExtensionProperties(VkPhysicalDevice physical_device, const char* layer, uint32_t* count, VkExtensionProperties* properties)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(physical_device);
   if (!dispatch || !dispatch->enumerate_device_extension_properties)
      return VK_ERROR_INITIALIZATION_FAILED;
   const PFN_vkEnumerateDeviceExtensionProperties next = dispatch->enumerate_device_extension_properties;
   if (layer || !dispatch->is_dxvk || !IsFollowed() || Vulkan::IsProviderCall(_ReturnAddress()))
      return next(physical_device, layer, count, properties);
   std::vector<std::string_view> hidden = Effects::FG::Vulkan::GetHiddenExtensions(physical_device, *dispatch);
   if (Display::Swapchain::UpgradesBuffer())
      hidden.push_back(VK_KHR_SWAPCHAIN_MUTABLE_FORMAT_EXTENSION_NAME);
   const bool sets = Vulkan::BindsDxvkThroughSets();
   if (sets)
      hidden.insert(hidden.end(), {VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME});
   if (static std::atomic<bool> told = false; !told.exchange(true))
   {
      const char* const reason = sets ? "the mod runs code at the game's draws" : "the mod runs no code at the game's draws";
      Log::Info("Vulkan: DXVK binds {} ({})", sets ? "through descriptor sets, its descriptor heaps and buffers are off" : "as it chooses",
         Vulkan::GetRequirementOptions().dxvk_sets ? "the mod's choice" : reason);
   }
   if (hidden.empty())
      return next(physical_device, layer, count, properties);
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

VkResult VKAPI_CALL DetourCreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo* create_info,
   const VkAllocationCallbacks* allocator, VkDevice* device)
{
   const std::shared_ptr<InstanceDispatch> instance_dispatch = Vulkan::FindInstance(physical_device);
   const VkInstance instance = instance_dispatch ? instance_dispatch->instance : VK_NULL_HANDLE;
   VkLayerDeviceCreateInfo* const link_info = FindLoaderInfo(create_info, VK_LAYER_LINK_INFO);
   PFN_vkGetInstanceProcAddr next_gipa = instance_dispatch ? instance_dispatch->get_instance_proc_addr : original_get_instance_proc_addr;
   PFN_vkGetDeviceProcAddr next_gdpa = original_get_device_proc_addr;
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

   CreatedDevice created;
   {
      Scope::Guard scope;
      created = CreateDeviceWithRequirements(next_create, instance_dispatch.get(), is_layer ? link_info : nullptr, physical_device, *create_info, allocator, device);
      Effects::FG::Vulkan::RestoreEnvironment();
   }
   if (created.result != VK_SUCCESS || !device || !*device)
      return created.result;
   if (!next_gdpa && next_gipa)
      next_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(next_gipa(instance, "vkGetDeviceProcAddr"));
   Vulkan::RegisterDevice(*device, physical_device, instance, next_gipa, next_gdpa, FindGraphicsQueueFamily(instance_dispatch.get(), physical_device, *create_info),
      std::move(created.creation));
   // The loader's callback is what makes a dispatchable handle that a layer asked for itself usable by the layers below
   if (const auto* const callback = FindLoaderInfo(create_info, VK_LOADER_DATA_CALLBACK); callback && is_layer)
      Vulkan::SetLoaderDataSetter(*device, callback->u.pfnSetDeviceLoaderData);
   if (created.plan.provider)
      Effects::FG::Vulkan::OnCreateDevice(*device, std::move(created.plan), created.queues);
   Tracking::Vulkan::OnCreateDevice(*device);
   Tracking::Vulkan::Splits::OnCreateDevice(*device);
   Validation::Vulkan::Progress::OnCreateDevice(*device);
   Validation::Vulkan::BufferAddresses::OnCreateDevice(*device);
#if DEVELOPMENT
   Trace::Stats::Vulkan::RecordDevice(physical_device, *create_info);
#endif
   Scope::Guard scope;
   Handlers::Vulkan::PostCreateDevice(*device, physical_device, instance_dispatch.get());
   Effects::MotionVectors::Vulkan::OnCreateDevice(*device);
   Resources::Upgrade::Vulkan::OnCreateDevice(*device);
   Shaders::Variants::Vulkan::OnCreateDevice(*device);
   Shaders::Variants::Vulkan::ShaderObjects::OnCreateDevice(*device);
   if (const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(*device))
      dispatch->is_complete.store(true, std::memory_order_release);
   return created.result;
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
      DestroyLateSwapchains(device, VK_NULL_HANDLE, UINT64_MAX); // The game's own work is over, and so is Luma's soon
      Shaders::Variants::Vulkan::ShaderObjects::OnDestroyDevice(device);
      Shaders::Variants::Vulkan::OnDestroyDevice(device);
      Handlers::Vulkan::OnDeviceDestroyed(device);
      Resources::Upgrade::Vulkan::OnDestroyDevice(device);
#if DEVELOPMENT
      Trace::GpuTimer::Release(*dispatch);
      Trace::DebugDraw::Vulkan::Release(device);
      Trace::Readback::Vulkan::OnDestroyDevice(*dispatch);
      Trace::Stats::Vulkan::ForgetDevice(device);
#endif
      Tracking::Vulkan::OnDestroyDevice(device);
      Tracking::Vulkan::Splits::OnDestroyDevice(*dispatch);
      // After: the command buffers held on to them
      Effects::MotionVectors::Vulkan::OnDestroyDevice(*dispatch);
      Effects::SR::Vulkan::OnDestroyDevice(*dispatch);
      Draw::Vulkan::OnDestroyDevice(*dispatch);
      Resources::Samplers::Vulkan::OnDestroyDevice(*dispatch);
      Resources::CBufferReadback::Vulkan::OnDestroyDevice(*dispatch);
      Resources::Database::Vulkan::OnDestroyDevice(*dispatch);
      Effects::FG::Vulkan::OnDestroyDevice(*dispatch);
      Effects::SR::Vulkan::NgxSession::OnDestroyDevice(device);
      Validation::Vulkan::Progress::OnDestroyDevice(*dispatch);
      Validation::Vulkan::BufferAddresses::OnDestroyDevice(device);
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

// Everything Luma has on the swapchain
void ReleaseSwapchain(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   if (Effects::FG::Vulkan::OwnsSwapchain(dispatch, swapchain))
      Effects::FG::Vulkan::Suspend(dispatch);
   Handlers::Vulkan::OnDestroySwapchain(dispatch.device, swapchain);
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

void DestroySwapchain(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator)
{
   ReleaseSwapchain(dispatch, swapchain);
   Handlers::Vulkan::ReleaseOutput();
   dispatch.destroy_swapchain(dispatch.device, swapchain, allocator);
}

// See TakeFinished
void DestroyLateSwapchains(VkDevice device, VkSurfaceKHR surface, uint64_t timeout_ns)
{
   while (const std::optional<Vulkan::LateSwapchains::Entry> late = Vulkan::LateSwapchains::TakeFinished(device, surface, timeout_ns))
   {
      if (const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(late->device))
         DestroySwapchain(*dispatch, late->swapchain, late->allocator ? &*late->allocator : nullptr);
   }
}

VkResult VKAPI_CALL DetourCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* create_info,
   const VkAllocationCallbacks* allocator, VkSwapchainKHR* swapchain)
{
   namespace Swapchains = Display::Swapchain::Vulkan;
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->create_swapchain)
      return VK_ERROR_EXTENSION_NOT_PRESENT;
   // Frame generation's own, below Luma's
   if (Swapchains::IsCreatingSwapchain())
      return dispatch->create_swapchain(device, create_info, allocator, swapchain);

   VkSwapchainCreateInfoKHR game_info = *create_info;
   std::vector<uint32_t> families;
   const bool windowed = Handlers::Vulkan::PreCreateSwapchain(*dispatch, game_info, families);
   create_info = &game_info;
   const HWND window = Vulkan::FindSurfaceWindow(create_info->surface);
   const VkSwapchainCreateInfoKHR told_info = game_info; // For the events, with the old swapchain
   if (Effects::FG::Vulkan::OwnsSwapchain(*dispatch, create_info->oldSwapchain))
   {
      Scope::Guard scope;
      Effects::FG::Vulkan::Suspend(*dispatch);
      std::shared_ptr<const void> game_images = Swapchains::RetireMirror(device, create_info->oldSwapchain);
      ReleaseSwapchain(*dispatch, create_info->oldSwapchain);
      Effects::FG::Vulkan::Retire(*dispatch, create_info->oldSwapchain, std::move(game_images));
   }
   if (Effects::FG::Vulkan::IsRetired(*dispatch, create_info->oldSwapchain))
      game_info.oldSwapchain = VK_NULL_HANDLE;
   {
      Scope::Guard scope;
      DestroyLateSwapchains(device, VK_NULL_HANDLE, 0);
   }
   if (game_info.oldSwapchain == VK_NULL_HANDLE)
      game_info.oldSwapchain = Vulkan::LateSwapchains::Replace(create_info->surface);
   Swapchains::Request request;
   Swapchains::MakeRequest(*dispatch, *create_info, window, windowed, request);
   VkSwapchainCreateInfoKHR used_info = request.info;
#if DEVELOPMENT
   if (dispatch->objects)
      used_info = Tracking::Vulkan::GetReadableInfo(*dispatch, request.info); // For the readbacks
#endif
   const void* captured_dxgi = nullptr;
   // Do not enter Scope::Guard here so DXGIHooks can observe driver-internal Vulkan-on-DXGI swapchain creation
   const auto create = [&] {
      Swapchains::CreationScope creation_scope(device, window);
      if (request.managed && dispatch->frame_generation)
         *swapchain = Effects::FG::Vulkan::CreateSwapchain(*dispatch, used_info, window);
      const bool has_provider = request.managed && dispatch->frame_generation && *swapchain != VK_NULL_HANDLE;
      if (!has_provider)
         Swapchains::FallBackToSdr(*dispatch, *create_info, request, used_info);
      const VkResult created = has_provider ? VK_SUCCESS : dispatch->create_swapchain(device, &used_info, allocator, swapchain);
      captured_dxgi = creation_scope.captured_dxgi_swapchain;
      return created;
   };
   VkResult result = create();
   std::vector<VkImage> images;
   if (result == VK_SUCCESS)
   {
      Scope::Guard scope;
      images = dispatch->GetSwapchainImages(*swapchain);
      if (request.managed && !Swapchains::AddMirror(*dispatch, *swapchain, *create_info, request, window, images))
      {
         dispatch->destroy_swapchain(device, *swapchain, allocator); // Also a provider's: its device has frame generation's function
         *swapchain = VK_NULL_HANDLE;
         result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
   }
   // As the game asked if the driver refuses Luma's, or Luma can't present to it
   if (result != VK_SUCCESS && (request.managed || used_info.imageUsage != create_info->imageUsage || used_info.pNext != create_info->pNext))
   {
      Log::Warning("Vulkan: Luma's swapchain failed ({}), creating the game's", int(result));
      request.managed = false;
      used_info = *create_info;
      // Vulkan retires the old swapchain even when its replacement fails, and a retired one can't be given again
      used_info.oldSwapchain = VK_NULL_HANDLE;
      result = create();
      // It wasn't retired if the call didn't get to the driver, and still has the window: VK_ERROR_NATIVE_WINDOW_IN_USE_KHR from NVIDIA's,
      // VK_ERROR_FORMAT_NOT_SUPPORTED from AMD's
      constexpr std::array OTHER_CAUSES = {VK_SUCCESS, VK_ERROR_DEVICE_LOST, VK_ERROR_SURFACE_LOST_KHR, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY};
      if (create_info->oldSwapchain != VK_NULL_HANDLE && !std::ranges::contains(OTHER_CAUSES, result))
      {
         used_info.oldSwapchain = create_info->oldSwapchain;
         result = create();
      }
      if (result == VK_SUCCESS)
         images = dispatch->GetSwapchainImages(*swapchain);
   }
   if (result != VK_SUCCESS)
   {
      Handlers::Vulkan::ReleaseOutput(); // Frame generation's old one is gone already
      return result;
   }

   Scope::Guard scope;
   Resources::Upgrade::Vulkan::SetSwapchain(*dispatch, *create_info, request.managed ? Swapchains::GetGameImagesInfo(*dispatch, *create_info).imageFormat : used_info.imageFormat);
   if (dispatch->objects)
   {
      for (const VkImage image : request.managed || used_info.imageUsage == create_info->imageUsage ? std::span<const VkImage>() : images)
         Resources::Upgrade::Vulkan::AddSwapchainImage(*dispatch, image, *create_info, used_info.imageFormat, used_info.imageUsage);
      Tracking::Vulkan::AddSwapchainImages(*dispatch->objects, *swapchain, used_info, images);
      if (request.managed)
         Tracking::Vulkan::AddSwapchainImages(*dispatch->objects, *swapchain, Swapchains::GetGameImagesInfo(*dispatch, *create_info), Swapchains::GetGameImages(device, *swapchain),
            create_info->imageFormat);
   }
   const Swapchains::SwapchainInfo info = {
      .swapchain = *swapchain,
      .device = device,
      .surface = create_info->surface,
      .window = window,
      .width = used_info.imageExtent.width,
      .height = used_info.imageExtent.height,
      .format = used_info.imageFormat,
      .color_space = used_info.imageColorSpace,
      .present_mode = used_info.presentMode,
      .image_count = uint32_t(images.size()),
      .path = captured_dxgi ? Swapchains::PresentationPath::VulkanOnDxgi : Swapchains::PresentationPath::NativeVulkan,
      .dxgi_swapchain = captured_dxgi,
      .present_layout = Effects::FG::Vulkan::GetPresentLayout(*dispatch, *swapchain),
      .low_latency = !Effects::FG::Vulkan::OwnsSwapchain(*dispatch, *swapchain) && Swapchains::HasLatencyMode(*dispatch, used_info),
      .concurrent = used_info.imageSharingMode == VK_SHARING_MODE_CONCURRENT,
      .exclusive_replaced = request.exclusive_replaced && !Swapchains::AsksExclusive(used_info),
   };
   Handlers::Vulkan::PostCreateSwapchain(*dispatch, info, told_info);
   return result;
}

VkResult VKAPI_CALL DetourGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->get_swapchain_images)
      return VK_ERROR_DEVICE_LOST;
   const std::vector<VkImage> game_images = (Scope::IsActive() ? std::vector<VkImage>() : Display::Swapchain::Vulkan::GetGameImages(device, swapchain));
   if (game_images.empty())
      return dispatch->get_swapchain_images(device, swapchain, count, images);
   if (!images)
   {
      *count = uint32_t(game_images.size());
      return VK_SUCCESS;
   }
   *count = std::min(*count, uint32_t(game_images.size()));
   std::copy_n(game_images.begin(), *count, images);
   return *count < game_images.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

void VKAPI_CALL DetourDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->destroy_swapchain)
      return;
   Scope::Guard scope;
   if (Effects::FG::Vulkan::ForgetRetired(*dispatch, swapchain))
      return;
   if (swapchain == VK_NULL_HANDLE)
      return;
   // Usually it's over: the game waited for its own. Frame generation has a swapchain of its own, which waits by itself.
   const std::optional<Display::Swapchain::Vulkan::SwapchainInfo> info = Display::Swapchain::Vulkan::Find(device, swapchain);
   if (info && !Effects::FG::Vulkan::OwnsSwapchain(*dispatch, swapchain) && !Handlers::Vulkan::WaitForSwapchain(device, swapchain, 100'000'000))
   {
      Log::Info("Vulkan: swapchain {} stays until the GPU is done with it", reinterpret_cast<const void*>(swapchain));
      Vulkan::LateSwapchains::Add({.device = device,
         .swapchain = swapchain,
         .surface = info->surface,
         .allocator = allocator ? std::optional(*allocator) : std::nullopt,
         .replaced = Display::Swapchain::Vulkan::IsReplaced(device, swapchain)});
      return;
   }
   DestroySwapchain(*dispatch, swapchain, allocator);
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
   // As on DXGI: a swapchain Luma presents to keeps Luma's own, which describes what it presents
   const bool spoofs = !Scope::IsActive() && Settings::Get(Display::Keys::SPOOF_SDR_DISPLAY);
   for (uint32_t i = 0; i < count; i++)
   {
      if (Scope::IsActive() || (!spoofs && !Display::Swapchain::Vulkan::HasMirror(device, swapchains[i])))
         dispatch->functions.SetHdrMetadataEXT(device, 1, &swapchains[i], &metadata[i]);
   }
}

// Exclusive fullscreen that a borderless window replaced: the swapchain was made without it
bool ReplacesExclusive(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain)
{
   const std::optional<Display::Swapchain::Vulkan::SwapchainInfo> info = Display::Swapchain::Vulkan::Find(dispatch.device, swapchain);
   return info ? info->exclusive_replaced : Effects::FG::Vulkan::IsRetired(dispatch, swapchain);
}

VkResult VKAPI_CALL DetourAcquireFullScreenExclusiveModeEXT(VkDevice device, VkSwapchainKHR swapchain)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   if (!dispatch || !dispatch->functions.AcquireFullScreenExclusiveModeEXT)
      return VK_ERROR_DEVICE_LOST;
   if (Scope::IsActive() || !ReplacesExclusive(*dispatch, swapchain))
      return dispatch->functions.AcquireFullScreenExclusiveModeEXT(device, swapchain);
   if (const std::optional<Display::Swapchain::Vulkan::SwapchainInfo> info = Display::Swapchain::Vulkan::Find(device, swapchain))
      System::Window::MakeBorderless(info->window);
   return VK_SUCCESS;
}

// The window stays: a Vulkan game changes its own
VkResult VKAPI_CALL DetourReleaseFullScreenExclusiveModeEXT(VkDevice device, VkSwapchainKHR swapchain)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   if (!dispatch || !dispatch->functions.ReleaseFullScreenExclusiveModeEXT)
      return VK_ERROR_DEVICE_LOST;
   return !Scope::IsActive() && ReplacesExclusive(*dispatch, swapchain) ? VK_SUCCESS : dispatch->functions.ReleaseFullScreenExclusiveModeEXT(device, swapchain);
}

// Hooked for the report alone (Validation::WantsDred): a game often waits for the frame that lost the device before it presents or submits again
VkResult VKAPI_CALL DetourWaitForFences(VkDevice device, uint32_t count, const VkFence* fences, VkBool32 all, uint64_t timeout)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   const VkResult result = dispatch && dispatch->functions.WaitForFences ? dispatch->functions.WaitForFences(device, count, fences, all, timeout) : VK_ERROR_DEVICE_LOST;
   if (dispatch && result == VK_ERROR_DEVICE_LOST)
      Validation::Vulkan::ReportDeviceLost(*dispatch, "vkWaitForFences");
   return result;
}

VkResult VKAPI_CALL DetourGetFenceStatus(VkDevice device, VkFence fence)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   const VkResult result = dispatch && dispatch->functions.GetFenceStatus ? dispatch->functions.GetFenceStatus(device, fence) : VK_ERROR_DEVICE_LOST;
   if (dispatch && result == VK_ERROR_DEVICE_LOST)
      Validation::Vulkan::ReportDeviceLost(*dispatch, "vkGetFenceStatus");
   return result;
}

// The same: the report names the objects as the game does
VkResult VKAPI_CALL DetourSetDebugUtilsObjectNameEXT(VkDevice device, const VkDebugUtilsObjectNameInfoEXT* info)
{
   const DeviceDispatch* dispatch = Vulkan::FindDeviceCached(device);
   if (!dispatch || !dispatch->functions.SetDebugUtilsObjectNameEXT)
      return VK_SUCCESS; // It changes nothing the game sees
   Validation::Vulkan::NameObject(*info);
   return dispatch->functions.SetDebugUtilsObjectNameEXT(device, info);
}

VkResult VKAPI_CALL DetourQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* present_info)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(queue);
   if (!dispatch || !dispatch->queue_present)
      return VK_ERROR_DEVICE_LOST;
   Effects::SR::Vulkan::FinishDraws(*dispatch);
   const auto present = [&](const VkPresentInfoKHR* info) {
      const Vulkan::QueueCall call(*dispatch, queue, Vulkan::QueueCall::Kind::Present);
      return dispatch->queue_present(queue, info);
   };
   if (!present_info || present_info->swapchainCount == 0 || Scope::IsActive())
      return present(present_info);

   Scope::Guard scope;
   DestroyLateSwapchains(dispatch->device, VK_NULL_HANDLE, 0);
   VkPresentInfoKHR modified = *present_info;
   const VkSemaphore semaphore = Handlers::Vulkan::PrePresent(*dispatch, queue, *present_info);
   if (semaphore != VK_NULL_HANDLE)
   {
      modified.waitSemaphoreCount = 1;
      modified.pWaitSemaphores = &semaphore;
   }
   VkPresentIdKHR ids;
   Effects::LowLatency::Vulkan::AddPresentId(*dispatch, modified, ids);
   const VkResult result = present(&modified);
   if (result == VK_ERROR_DEVICE_LOST)
      Validation::Vulkan::ReportDeviceLost(*dispatch, "vkQueuePresentKHR");
   Handlers::Vulkan::PostPresent(*dispatch, *present_info, result);
   // Last, it can sleep: the game's next frame starts when it returns
   Effects::LowLatency::Vulkan::FinishPresent(*dispatch, *present_info);
   return Display::Swapchain::Vulkan::AskForReplacement(dispatch->device, *present_info, result);
}

// VK_NV_low_latency2's calls of the game or a tool, passed on. Luma's own go straight to the driver.
const DeviceDispatch& FindLatencyDevice(VkDevice device, const void* caller)
{
   if (!Scope::IsActive() && !Scope::IsIgnoredCaller(caller))
      Effects::LowLatency::Vulkan::CountGameCall();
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
   if (Validation::WantsDred())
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
   LUMA_DETOUR(EnumerateDeviceExtensionProperties)
   LUMA_DETOUR(CreateDevice)
   // What it returns is for all the devices of the instance, with frame generation or without
   if (PFN_vkVoidFunction detour = Effects::FG::IsNeeded() ? LookupFrameGenerationDetour(name) : nullptr)
      return detour;
   return LookupDeviceDetour(name);
}

#undef LUMA_DETOUR

PFN_vkVoidFunction VKAPI_CALL DetourGetDeviceProcAddr(VkDevice device, const char* name)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Vulkan::FindDevice(device);
   PFN_vkGetDeviceProcAddr next = dispatch && dispatch->get_device_proc_addr ? dispatch->get_device_proc_addr : original_get_device_proc_addr;
   if (!name)
      return nullptr;
   // A device made inside Luma's work or a driver's (AMD's makes a D3D11 one to present, which DXVK can run) isn't followed: the detours
   // couldn't pass its calls on
   PFN_vkVoidFunction detour = dispatch ? LookupDeviceDetour(name) : nullptr;
   if (dispatch && dispatch->frame_generation && !detour)
      detour = LookupFrameGenerationDetour(name);
   // Only return extension detours if the underlying driver actually supports the extension
   if (detour)
      return !next || next(device, name) ? detour : nullptr;
   Vulkan::ReportUnfollowed(name);
   return next ? next(device, name) : nullptr;
}

PFN_vkVoidFunction VKAPI_CALL DetourGetInstanceProcAddr(VkInstance instance, const char* name)
{
   const std::shared_ptr<InstanceDispatch> dispatch = Vulkan::FindInstance(instance);
   PFN_vkGetInstanceProcAddr next = dispatch && dispatch->get_instance_proc_addr ? dispatch->get_instance_proc_addr : original_get_instance_proc_addr;
   if (!name)
      return nullptr;
   // A layer is asked by the loader alone, for its table of the instance's functions
   const bool followed = instance == VK_NULL_HANDLE || (dispatch && (Vulkan::IsLayer() || !Scope::IsActive()));
   if (PFN_vkVoidFunction detour = followed ? LookupInstanceDetour(name) : nullptr)
      return instance == VK_NULL_HANDLE || !next || next(instance, name) ? detour : nullptr;
   Vulkan::ReportUnfollowed(name);
   return next ? next(instance, name) : nullptr;
}

// The exports of the loader. With Luma in its chain, the game has to get the loader's own functions: they make the handles it uses.
PFN_vkVoidFunction VKAPI_CALL DetourExportedGetDeviceProcAddr(VkDevice device, const char* name)
{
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
   if (Validation::WantsDred())
   {
      const Hook lost_device_hooks[] = {
         Vulkan::DeviceExportHook<&DetourWaitForFences>("vkWaitForFences"),
         Vulkan::DeviceExportHook<&DetourGetFenceStatus>("vkGetFenceStatus"),
      };
      Declare(lost_device_hooks);
   }
   if (Effects::FG::IsNeeded())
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
