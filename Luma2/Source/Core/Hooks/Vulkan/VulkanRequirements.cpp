#include "Hooks/Vulkan/VulkanRequirements.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "Display/Swapchain.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/Vulkan/VulkanDeviceStructures.hpp"
#include "Hooks/Vulkan/VulkanUpscalerFeatures.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#include "Utils/Vulkan/VulkanLayers.hpp"
#include "Validation/Validation.hpp"
#include "Validation/Vulkan/VulkanBufferAddresses.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
using Utils::Vulkan::FindInChain;

// Enough for every upscaler SDK. Newer than the driver's isn't asked for.
constexpr uint32_t WANTED_API_VERSION = VK_API_VERSION_1_3;

// What NVSDK_NGX_VULKAN_GetFeature*ExtensionRequirements returns for DLSS, without that of a feature (UPSCALER_FEATURES). Asking NGX here would
// load it inside the game's create call.
constexpr const char* UPSCALER_INSTANCE_EXTENSIONS[] = {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME};
constexpr const char* UPSCALER_DEVICE_EXTENSIONS[] = {
#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
   // The 64 bit helper has NGX: its textures and fences are imported (Resources::Imports::Vulkan)
   VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
   VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
#else
   VK_NVX_BINARY_IMPORT_EXTENSION_NAME,
   VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME,
   VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
#endif
};

// Of frame generation, where the instance stays below the versions that took them
constexpr const char* FRAME_GENERATION_INSTANCE_EXTENSIONS[] = {VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME};

// For the HDR output, whatever the game's version: what the surface can present in HDR, and the metadata
constexpr const char* DISPLAY_INSTANCE_EXTENSION = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
constexpr const char* DISPLAY_DEVICE_EXTENSION = VK_EXT_HDR_METADATA_EXTENSION_NAME;

// For a swapchain of another size than its window (Development.Swapchain.Scale): VK_EXT_swapchain_maintenance1's
constexpr const char* SCALING_INSTANCE_EXTENSIONS[] = {VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME};

// DXC gives HLSL's cbuffers D3D's layout, which Vulkan 1.0 doesn't allow without it (1.1 has it)
constexpr const char* LAYOUT_DEVICE_EXTENSION = VK_KHR_RELAXED_BLOCK_LAYOUT_EXTENSION_NAME;

// For Luma's own samplers and passes
constexpr VkBool32 VkPhysicalDeviceFeatures::* DRAW_FEATURES[] = {
   &VkPhysicalDeviceFeatures::samplerAnisotropy, &VkPhysicalDeviceFeatures::sampleRateShading, &VkPhysicalDeviceFeatures::fragmentStoresAndAtomics};
// HLSL's storage images don't say their format, and the game's shaders don't know that of an upgraded one
constexpr VkBool32 VkPhysicalDeviceFeatures::* STORAGE_FEATURES[] = {&VkPhysicalDeviceFeatures::shaderStorageImageReadWithoutFormat,
   &VkPhysicalDeviceFeatures::shaderStorageImageWriteWithoutFormat};
// Of FSR's shaders, the first one always
constexpr VkBool32 VkPhysicalDeviceFeatures::* FSR_FEATURES[] = {
   &VkPhysicalDeviceFeatures::shaderInt16, &VkPhysicalDeviceFeatures::shaderStorageImageExtendedFormats, &VkPhysicalDeviceFeatures::shaderImageGatherExtended};

#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE
constexpr uint8_t BUILT_SDKS = SR_BRIDGE;
#else
constexpr uint8_t BUILT_SDKS = SDK_NGX
#if defined(LUMA_USE_XESS) && LUMA_USE_XESS
   | SDK_XESS
#endif
#if defined(LUMA_USE_FSR4) && LUMA_USE_FSR4
   | SDK_FSR
#endif
   ;
#endif

RequirementOptions requirement_options;

// The features are read through a 1.1 function
bool CanReadFeatures(const InstanceDispatch& instance_dispatch)
{
   return instance_dispatch.api_version >= VK_API_VERSION_1_1 && instance_dispatch.get_physical_device_features2;
}

bool Contains(std::span<const char* const> extensions, std::string_view name)
{
   return std::ranges::any_of(extensions, [name](const char* extension) { return name == extension; });
}

bool Contains(const std::vector<VkExtensionProperties>& extensions, std::string_view name)
{
   return std::ranges::any_of(extensions, [name](const VkExtensionProperties& extension) { return name == extension.extensionName; });
}

// The vkGetLatencyTimingsNV of its first revision takes other arguments
bool HasLowLatency2(const std::vector<VkExtensionProperties>& extensions)
{
   constexpr uint32_t CHANGED_TIMINGS = 2;
   return std::ranges::any_of(extensions, [](const VkExtensionProperties& extension) {
      return std::string_view(extension.extensionName) == VK_NV_LOW_LATENCY_2_EXTENSION_NAME && extension.specVersion >= CHANGED_TIMINGS;
   });
}

// `enumerate` is the instance's or the device's call without what comes before the count
std::vector<VkExtensionProperties> ReadExtensions(const auto& enumerate)
{
   uint32_t count = 0;
   enumerate(&count, nullptr);
   std::vector<VkExtensionProperties> available(count);
   enumerate(&count, available.data());
   available.resize(count);
   return available;
}

std::vector<VkExtensionProperties> GetAvailableExtensions(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch)
{
   return ReadExtensions(std::bind_front(instance_dispatch.enumerate_device_extension_properties, physical_device, nullptr));
}

// Of the users' features and those wanted, the ones the device has with their extension
std::vector<const UpscalerFeatureInfo*> FindSupported(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch,
   const std::vector<VkExtensionProperties>& available, uint8_t users, const UpscalerFeatures& wanted = {})
{
   std::vector<const UpscalerFeatureInfo*> features;
   std::vector<std::unique_ptr<std::byte[]>> structures;
   VkPhysicalDeviceFeatures2 query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
   for (const UpscalerFeatureInfo& feature : UPSCALER_FEATURES)
   {
      if ((!(feature.sdks & users) && !wanted[size_t(feature.feature)]) || !Contains(available, feature.extension))
         continue;
      features.push_back(&feature);
      if (FindInChain<VkBaseInStructure>(query.pNext, feature.type))
         continue;
      auto* const structure = reinterpret_cast<VkBaseOutStructure*>(structures.emplace_back(std::make_unique<std::byte[]>(GetDeviceStructure(feature.type).size)).get());
      structure->sType = feature.type;
      structure->pNext = static_cast<VkBaseOutStructure*>(query.pNext);
      query.pNext = structure;
   }
   instance_dispatch.get_physical_device_features2(physical_device, &query);
   std::erase_if(features, [&](const UpscalerFeatureInfo* feature) { return !GetFeature(FindInChain<VkBaseInStructure>(query.pNext, feature->type), feature->offset); });
   return features;
}

// Zeros when they can't be read
template <typename Properties>
Properties GetProperties(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, VkStructureType type)
{
   Properties properties = {.sType = type};
   VkPhysicalDeviceProperties2 query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &properties};
   if (!instance_dispatch.get_instance_proc_addr)
      return properties;
   if (const auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(instance_dispatch.get_instance_proc_addr(instance_dispatch.instance, "vkGetPhysicalDeviceProperties2")))
      get_properties(physical_device, &query);
   return properties;
}

// Without it the game's own descriptor buffers would need another usage
bool HasBufferlessPushes(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch)
{
   return GetProperties<VkPhysicalDeviceDescriptorBufferPropertiesEXT>(physical_device, instance_dispatch, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT)
      .bufferlessPushDescriptors;
}

DescriptorModels GetDescriptorModels(const VkDeviceCreateInfo& info, VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch)
{
   const std::span extensions(info.ppEnabledExtensionNames, info.enabledExtensionCount);
   DescriptorModels models;
   if (Contains(extensions, VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME))
   {
      models.heap_properties = GetProperties<VkPhysicalDeviceDescriptorHeapPropertiesEXT>(
         physical_device, instance_dispatch, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT);
      models.heap_properties.pNext = nullptr;
      models.max_push_data = uint32_t(models.heap_properties.maxPushDataSize);
   }
   models.heaps = models.max_push_data != 0;
   const auto* const buffers =
      FindInChain<VkPhysicalDeviceDescriptorBufferFeaturesEXT>(info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT);
   models.pushes_with_buffers = Contains(extensions, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME) && Contains(extensions, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) && buffers &&
      buffers->descriptorBuffer && buffers->descriptorBufferPushDescriptors && HasBufferlessPushes(physical_device, instance_dispatch);
   if (models.pushes_with_buffers)
      models.max_push_descriptors = GetProperties<VkPhysicalDevicePushDescriptorPropertiesKHR>(
         physical_device, instance_dispatch, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR)
                                       .maxPushDescriptors;
   return models;
}

bool HasFeature(const VkDeviceCreateInfo& info, const UpscalerFeatureInfo& feature)
{
   const VkBaseInStructure* const core = FindInChain<VkBaseInStructure>(info.pNext, feature.core_type);
   const VkBaseInStructure* const own = FindInChain<VkBaseInStructure>(info.pNext, feature.type);
   return (core && GetFeature(core, feature.core_offset)) || (own && GetFeature(own, feature.offset));
}
} // namespace

void SetRequirementOptions(const RequirementOptions& options)
{
   requirement_options = options;
}

const RequirementOptions& GetRequirementOptions() { return requirement_options; }

bool BindsDxvkThroughSets()
{
   const Functions functions = Game::Registry::GetVulkanEventFunctions();
   return requirement_options.dxvk_sets.value_or(
      Game::Registry::HasVulkanDrawCallbacks() || functions[size_t(Function::Draw)] || functions[size_t(Function::Dispatch)]);
}

InstanceRequirements::InstanceRequirements(const VkInstanceCreateInfo& game_info, PFN_vkGetInstanceProcAddr next_gipa) : info(game_info)
{
   application = game_info.pApplicationInfo ? *game_info.pApplicationInfo : VkApplicationInfo{.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO};
   // Zero means 1.0
   application.apiVersion = std::max(application.apiVersion, VK_API_VERSION_1_0);
   if (!next_gipa)
      return;

   const uint32_t game_version = application.apiVersion;
   // A 1.0 loader doesn't have it
   if (const auto enumerate_version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(next_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
      enumerate_version && requirement_options.upscalers)
   {
      uint32_t loader_version = VK_API_VERSION_1_0;
      if (enumerate_version(&loader_version) == VK_SUCCESS)
         application.apiVersion = std::max(game_version, std::min(WANTED_API_VERSION, loader_version));
   }

   extensions.assign(game_info.ppEnabledExtensionNames, game_info.ppEnabledExtensionNames + game_info.enabledExtensionCount);
   std::vector<VkExtensionProperties> available;
   if (const auto enumerate_extensions =
          reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(next_gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties")))
      available = ReadExtensions(std::bind_front(enumerate_extensions, nullptr));
   const auto add = [&](const char* extension) {
      if (!Contains(extensions, extension) && Contains(available, extension))
         extensions.push_back(extension);
   };
   if (Contains(extensions, VK_KHR_SURFACE_EXTENSION_NAME))
   {
      add(DISPLAY_INSTANCE_EXTENSION);
      if (Display::Swapchain::StartsScaled())
      {
         for (const char* extension : SCALING_INSTANCE_EXTENSIONS)
            add(extension);
      }
   }
   if (requirement_options.upscalers)
   {
      for (const char* extension : UPSCALER_INSTANCE_EXTENSIONS)
         add(extension);
   }
   if (requirement_options.frame_generation)
   {
      for (const char* extension : FRAME_GENERATION_INSTANCE_EXTENSIONS)
         add(extension);
   }
   if (Validation::WantsDred())
      add(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

   changed = application.apiVersion != game_version || extensions.size() != game_info.enabledExtensionCount;
   if (!changed)
      return;
   Log::Info("Vulkan: instance raised from {}.{} to {}.{}, {} extensions added", VK_API_VERSION_MAJOR(game_version), VK_API_VERSION_MINOR(game_version),
      VK_API_VERSION_MAJOR(application.apiVersion), VK_API_VERSION_MINOR(application.apiVersion), extensions.size() - game_info.enabledExtensionCount);
   info.pApplicationInfo = &application;
   info.enabledExtensionCount = uint32_t(extensions.size());
   info.ppEnabledExtensionNames = extensions.data();
}

DeviceRequirements::DeviceRequirements(const VkDeviceCreateInfo& game_info, VkPhysicalDevice physical_device, const InstanceDispatch* instance_dispatch,
   const DeviceAdditions* additions)
    : info(game_info)
{
   if (!instance_dispatch || !instance_dispatch->enumerate_device_extension_properties)
   {
      refusal = "the instance isn't known";
      return;
   }

   const std::vector<VkExtensionProperties> available = GetAvailableExtensions(physical_device, *instance_dispatch);
   extensions.assign(game_info.ppEnabledExtensionNames, game_info.ppEnabledExtensionNames + game_info.enabledExtensionCount);
   const bool presents = Contains(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
   if (presents)
      AddExtension(DISPLAY_DEVICE_EXTENSION, available);
   if (presents && Display::Swapchain::StartsScaled())
      AddOptional(physical_device, *instance_dispatch, available, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME,
         VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT, offsetof(VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT, swapchainMaintenance1));
   if (Validation::WantsDred())
   {
      AddOptional(physical_device, *instance_dispatch, available, VK_EXT_DEVICE_FAULT_EXTENSION_NAME, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT,
         offsetof(VkPhysicalDeviceFaultFeaturesEXT, deviceFault));
      // Its reports are messages of VK_EXT_debug_utils, which the instance must have. With it the validation layer passes the driver's handles on, and NVIDIA's
      // driver gives new images those of a retired swapchain that still exists: the layer then takes images that live for destroyed ones.
      if (!Utils::Vulkan::IsValidationLayerLoaded() && instance_dispatch->get_instance_proc_addr && instance_dispatch->get_instance_proc_addr(instance_dispatch->instance, "vkCreateDebugUtilsMessengerEXT"))
      {
         AddOptional(physical_device, *instance_dispatch, available, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME,
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT, offsetof(VkPhysicalDeviceAddressBindingReportFeaturesEXT, reportAddressBinding));
         if (CanReadFeatures(*instance_dispatch) && Validation::Vulkan::BufferAddresses::IsNeeded(physical_device, *instance_dispatch))
            AddUpscalerFeatures(physical_device, *instance_dispatch, available, 0, UpscalerFeatures().set(size_t(UpscalerFeature::BufferDeviceAddress)));
      }
      AddExtension(VK_AMD_BUFFER_MARKER_EXTENSION_NAME, available);
   }
   if (instance_dispatch->api_version < VK_API_VERSION_1_1)
      AddExtension(LAYOUT_DEVICE_EXTENSION, available);
   std::vector<VkBool32 VkPhysicalDeviceFeatures::*> wanted;
   const bool draws = Game::Registry::HasVulkanDrawCallbacks() || Resources::Samplers::IsNeeded();
   if (draws)
      wanted.append_range(DRAW_FEATURES);
   const bool upscalers = requirement_options.upscalers && CanReadFeatures(*instance_dispatch);
   const bool reflex = requirement_options.low_latency && CanReadFeatures(*instance_dispatch) && presents && HasLowLatency2(available);
   const bool adds = additions && CanReadFeatures(*instance_dispatch);
   const uint8_t sdks = uint8_t((upscalers ? BUILT_SDKS : 0) | (adds ? additions->sdks : 0));
   if (draws || sdks || Resources::Mirrors::IsNeeded())
      wanted.append_range(STORAGE_FEATURES);
   if (sdks & SDK_FSR)
      wanted.append_range(FSR_FEATURES);
   if (!wanted.empty())
      AddFeatures(physical_device, *instance_dispatch, wanted);
   if (upscalers || reflex || adds)
      AddUpscalerFeatures(physical_device, *instance_dispatch, available, uint8_t(sdks | (reflex ? REFLEX : 0)),
         adds ? additions->features : UpscalerFeatures());
   // Only with both of its dependencies
   if (reflex && Contains(extensions, VK_KHR_PRESENT_ID_EXTENSION_NAME) && Contains(extensions, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME))
      AddExtension(VK_NV_LOW_LATENCY_2_EXTENSION_NAME, available);
   if (upscalers)
   {
      for (const char* extension : UPSCALER_DEVICE_EXTENSIONS)
         AddExtension(extension, available);
   }

   if (additions && !adds)
      refusal = "the instance is older than Vulkan 1.1";
   else if (adds)
   {
      for (const std::string& extension : additions->extensions)
      {
         AddExtension(extension.c_str(), available);
         if (refusal.empty() && !Contains(extensions, extension))
            refusal = "the device doesn't have " + extension;
      }
      if (refusal.empty())
         refusal = AddQueues(physical_device, *instance_dispatch, additions->queues);
   }

   AddDescriptorPushes(physical_device, *instance_dispatch, available);
   changed = info.pNext != game_info.pNext || info.pEnabledFeatures != game_info.pEnabledFeatures || extensions.size() != game_info.enabledExtensionCount ||
      info.pQueueCreateInfos != game_info.pQueueCreateInfos;
   info.enabledExtensionCount = uint32_t(extensions.size());
   info.ppEnabledExtensionNames = extensions.data();
   if (!adds || !refusal.empty())
      return;
   for (const UpscalerFeatureInfo& feature : UPSCALER_FEATURES)
   {
      if (additions->features[size_t(feature.feature)] && !HasFeature(info, feature))
         refusal = std::string("the device can't have the feature ") + feature.name;
   }
}

std::string DeviceRequirements::AddQueues(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, std::span<const DeviceAdditions::Queues> requests)
{
   const std::vector<VkQueueFamilyProperties> families = instance_dispatch.GetQueueFamilies(physical_device);
   if (families.empty())
      return "the queues of the device aren't known";
   std::vector<uint32_t> used(families.size());
   queue_infos.assign(info.pQueueCreateInfos, info.pQueueCreateInfos + info.queueCreateInfoCount);
   for (const VkDeviceQueueCreateInfo& queues : queue_infos)
   {
      if (queues.queueFamilyIndex < used.size())
         used[queues.queueFamilyIndex] += queues.queueCount;
   }
   for (const DeviceAdditions::Queues& request : requests)
   {
      const auto fits = [&](uint32_t family) {
         return (families[family].queueFlags & request.flags) == request.flags && families[family].queueCount >= used[family] + request.count &&
            (!request.presents ||
               (instance_dispatch.get_physical_device_win32_presentation_support &&
                  instance_dispatch.get_physical_device_win32_presentation_support(physical_device, family)));
      };
      // Away from the graphics family unless it's asked for: that's what the queues are for
      std::optional<uint32_t> found;
      for (uint32_t family = 0; family < families.size(); family++)
      {
         if (fits(family) && (!found || ((families[*found].queueFlags & VK_QUEUE_GRAPHICS_BIT) && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))))
            found = family;
      }
      if (!found)
         return std::format("the device has no {} more queues with flags 0x{:x}{}", request.count, request.flags, request.presents ? " that present" : "");
      added_queues.push_back({.family = *found, .first = used[*found]});
      used[*found] += request.count;
      // The family's protected queues are another entry
      auto entry = std::ranges::find_if(queue_infos, [&](const VkDeviceQueueCreateInfo& queues) { return queues.queueFamilyIndex == *found && queues.flags == 0; });
      if (entry == queue_infos.end())
         entry = queue_infos.insert(entry, {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = *found});
      std::vector<float>& own = priorities.emplace_back(entry->pQueuePriorities, entry->pQueuePriorities + entry->queueCount);
      own.resize(own.size() + request.count, 1.f);
      entry->queueCount = uint32_t(own.size());
      entry->pQueuePriorities = own.data();
   }
   info.queueCreateInfoCount = uint32_t(queue_infos.size());
   info.pQueueCreateInfos = queue_infos.data();
   return {};
}

void DeviceRequirements::AddExtension(const char* extension, const std::vector<VkExtensionProperties>& available)
{
   if (Contains(extensions, extension) || !Contains(available, extension))
      return;
   extensions.push_back(extension);
   Log::Info("Vulkan: device extension {} added", extension);
}

void DeviceRequirements::AddOptional(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, const std::vector<VkExtensionProperties>& available,
   const char* extension, VkStructureType type, size_t offset)
{
   const std::unique_ptr<std::byte[]> structure = std::make_unique<std::byte[]>(GetDeviceStructure(type).size);
   reinterpret_cast<VkBaseOutStructure*>(structure.get())->sType = type;
   VkPhysicalDeviceFeatures2 query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = structure.get()};
   if (CanReadFeatures(instance_dispatch) && Contains(available, extension))
      instance_dispatch.get_physical_device_features2(physical_device, &query);
   if (!GetFeature(static_cast<const void*>(structure.get()), offset) || !TurnOn(type, offset))
   {
      Log::Warning("Vulkan: the device can't have {}{}", extension, CanReadFeatures(instance_dispatch) ? "" : ", the game's instance is older than Vulkan 1.1");
      return;
   }
   AddExtension(extension, available);
}

void DeviceRequirements::AddDescriptorPushes(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, const std::vector<VkExtensionProperties>& available)
{
   const auto* const requested =
      FindInChain<VkPhysicalDeviceDescriptorBufferFeaturesEXT>(info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT);
   if (!requested || !requested->descriptorBuffer || !Contains(extensions, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME) ||
      !Contains(available, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) || !instance_dispatch.get_physical_device_features2)
      return;
   VkPhysicalDeviceDescriptorBufferFeaturesEXT supported = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
   VkPhysicalDeviceFeatures2 device_features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &supported};
   instance_dispatch.get_physical_device_features2(physical_device, &device_features);
   if (!supported.descriptorBufferPushDescriptors || !HasBufferlessPushes(physical_device, instance_dispatch))
      return;
   if (!requested->descriptorBufferPushDescriptors)
   {
      auto* const writable = reinterpret_cast<VkPhysicalDeviceDescriptorBufferFeaturesEXT*>(MakeWritable(requested->sType));
      if (!writable)
      {
         Log::Warning("Vulkan: pushed descriptors couldn't be turned on next to the game's descriptor buffers, its features are behind a structure Luma doesn't know");
         return;
      }
      writable->descriptorBufferPushDescriptors = VK_TRUE;
   }
   if (!Contains(extensions, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME))
      extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
}

void DeviceRequirements::AddFeatures(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch, std::span<VkBool32 VkPhysicalDeviceFeatures::* const> wanted_features)
{
   if (!instance_dispatch.get_physical_device_features)
      return;
   const VkPhysicalDeviceFeatures2* const game_features2 = FindInChain<VkPhysicalDeviceFeatures2>(info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
   VkPhysicalDeviceFeatures supported = {};
   instance_dispatch.get_physical_device_features(physical_device, &supported);
   // The game's are in one of two places, or nowhere
   if (game_features2)
      features = game_features2->features;
   else if (info.pEnabledFeatures)
      features = *info.pEnabledFeatures;
   bool added = false;
   for (VkBool32 VkPhysicalDeviceFeatures::* const wanted : wanted_features)
   {
      added |= supported.*wanted && !(features.*wanted);
      features.*wanted |= supported.*wanted;
   }
   if (!added)
      return;
   if (!game_features2)
      info.pEnabledFeatures = &features;
   else if (auto* const writable = reinterpret_cast<VkPhysicalDeviceFeatures2*>(MakeWritable(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)))
      writable->features = features;
   else
      Log::Warning("Vulkan: the features Luma's own shaders need couldn't be added, the game's are behind a structure Luma doesn't know");
}

DeviceCreation GetCreation(const VkDeviceCreateInfo& info, VkPhysicalDevice physical_device, const InstanceDispatch* instance_dispatch, const VkDeviceCreateInfo& game_info)
{
   DeviceCreation creation;
   const auto* group = FindInChain<VkDeviceGroupDeviceCreateInfo>(info.pNext, VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO);
   creation.device_group = group && group->physicalDeviceCount > 1;
   if (const VkPhysicalDeviceFeatures2* features2 = FindInChain<VkPhysicalDeviceFeatures2>(info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2); features2 || info.pEnabledFeatures)
   {
      const VkPhysicalDeviceFeatures& features = features2 ? features2->features : *info.pEnabledFeatures;
      creation.sampler_anisotropy = features.samplerAnisotropy;
      creation.sample_rate_shading = features.sampleRateShading;
      creation.pixel_shader_writes = features.fragmentStoresAndAtomics;
      creation.storage_read_without_format = features.shaderStorageImageReadWithoutFormat;
      creation.storage_write_without_format = features.shaderStorageImageWriteWithoutFormat;
      creation.shader_int16 = features.shaderInt16;
   }
   creation.extensions.assign(info.ppEnabledExtensionNames, info.ppEnabledExtensionNames + info.enabledExtensionCount);
   for (const UpscalerFeatureInfo& feature : UPSCALER_FEATURES)
   {
      creation.upscaler_features[size_t(feature.feature)] = HasFeature(info, feature);
      if (feature.feature == UpscalerFeature::PresentId)
         creation.game_present_ids = HasFeature(game_info, feature);
   }
   creation.game_present_ids |= std::ranges::contains(
      std::span(game_info.ppEnabledExtensionNames, game_info.enabledExtensionCount), std::string_view("VK_KHR_present_id2"), [](const char* name) { return std::string_view(name); });
   // FSR's frame generation has its upscaler's needs, also where that isn't built
   const uint8_t sdks = uint8_t((requirement_options.upscalers ? BUILT_SDKS : 0) | (requirement_options.frame_generation ? SDK_FSR : 0));
   if (instance_dispatch && sdks && CanReadFeatures(*instance_dispatch) && instance_dispatch->enumerate_device_extension_properties)
   {
      for (const UpscalerFeatureInfo* const feature :
         FindSupported(physical_device, *instance_dispatch, GetAvailableExtensions(physical_device, *instance_dispatch), sdks))
         creation.supported_features[size_t(feature->feature)] = true;
   }
   const auto* const maintenance =
      FindInChain<VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT>(info.pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT);
   creation.present_scaling = maintenance && maintenance->swapchainMaintenance1;
   creation.low_latency = std::ranges::contains(creation.extensions, VK_NV_LOW_LATENCY_2_EXTENSION_NAME) && creation.Has(UpscalerFeature::TimelineSemaphore) &&
      creation.Has(UpscalerFeature::PresentId) && instance_dispatch && instance_dispatch->enumerate_device_extension_properties &&
      HasLowLatency2(GetAvailableExtensions(physical_device, *instance_dispatch));
   if (!instance_dispatch)
      return creation;
   creation.descriptors = GetDescriptorModels(info, physical_device, *instance_dispatch);
   const std::vector<VkQueueFamilyProperties> families = instance_dispatch->GetQueueFamilies(physical_device);
   for (const VkDeviceQueueCreateInfo& queue : std::span(game_info.pQueueCreateInfos, game_info.queueCreateInfoCount))
   {
      const VkQueueFlags flags = queue.queueFamilyIndex < families.size() ? families[queue.queueFamilyIndex].queueFlags : 0;
      if (!(flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
      {
         creation.other_families.push_back(queue.queueFamilyIndex);
         continue;
      }
      if (std::ranges::contains(creation.queue_families, queue.queueFamilyIndex))
         continue;
      creation.queue_families.push_back(queue.queueFamilyIndex);
      if (!(flags & VK_QUEUE_GRAPHICS_BIT))
         creation.compute_families.push_back(queue.queueFamilyIndex);
   }
   return creation;
}

std::string FindMissingFeature(const DeviceCreation& creation, const void* wanted_chain)
{
   for (auto* structure = static_cast<const VkBaseInStructure*>(wanted_chain); structure; structure = structure->pNext)
   {
      const size_t end = GetDeviceStructure(structure->sType).end;
      if (end == 0)
         return std::format("VkStructureType {}", int32_t(structure->sType));
      for (size_t offset = sizeof(VkBaseInStructure); offset < end; offset += sizeof(VkBool32))
      {
         if (GetFeature(structure, offset) != VK_TRUE)
            continue;
         bool has = false;
         std::string name = std::format("feature {} of VkStructureType {}", (offset - sizeof(VkBaseInStructure)) / sizeof(VkBool32), int32_t(structure->sType));
         if (structure->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
         {
            constexpr size_t FEATURES = offsetof(VkPhysicalDeviceFeatures2, features);
            if (offset == FEATURES + offsetof(VkPhysicalDeviceFeatures, shaderStorageImageWriteWithoutFormat))
               has = creation.storage_write_without_format, name = "shaderStorageImageWriteWithoutFormat";
            else if (offset == FEATURES + offsetof(VkPhysicalDeviceFeatures, shaderStorageImageReadWithoutFormat))
               has = creation.storage_read_without_format, name = "shaderStorageImageReadWithoutFormat";
         }
         for (const UpscalerFeatureInfo& feature : UPSCALER_FEATURES)
         {
            if ((feature.type == structure->sType && feature.offset == offset) || (feature.core_type == structure->sType && feature.core_offset == offset))
               has = creation.Has(feature.feature), name = feature.name;
         }
         if (!has)
            return name;
      }
   }
   return {};
}

std::string FindMissingFeature(const DeviceCreation& creation, uint8_t sdk, std::span<const UpscalerFeature> needed)
{
   for (const UpscalerFeatureInfo& feature : UPSCALER_FEATURES)
   {
      const bool is_used = std::ranges::contains(needed, feature.feature) || ((feature.sdks & sdk) && creation.supported_features[size_t(feature.feature)]);
      if (is_used && !creation.Has(feature.feature))
         return feature.name;
   }
   return {};
}

void DeviceRequirements::AddUpscalerFeatures(VkPhysicalDevice physical_device, const InstanceDispatch& instance_dispatch,
   const std::vector<VkExtensionProperties>& available, uint8_t users, const UpscalerFeatures& wanted)
{
   std::string refused;
   for (const UpscalerFeatureInfo* const feature : FindSupported(physical_device, instance_dispatch, available, users, wanted))
   {
      // It can't be on without the other
      if (feature->feature == UpscalerFeature::Float8CooperativeMatrix && refused.contains("cooperativeMatrix"))
         continue;
      // The EXT version excludes the KHR one
      if (feature->feature == UpscalerFeature::BufferDeviceAddress && Contains(extensions, VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME))
         continue;
      const bool is_core = FindInChain<VkBaseInStructure>(info.pNext, feature->core_type) != nullptr;
      if (!TurnOn(is_core ? feature->core_type : feature->type, is_core ? feature->core_offset : feature->offset))
      {
         refused.append(refused.empty() ? "" : ", ").append(feature->name);
         continue;
      }
      // In Vulkan 1.2 its extension also asks for the `descriptorIndexing` of the game's structure, which stands for more than a card may have
      if (!is_core || std::string_view(feature->extension) != VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME)
         AddExtension(feature->extension, available);
   }
   if (!refused.empty())
      Log::Warning("Vulkan: features upscalers, Reflex or frame generation use couldn't be turned on, the game's are behind a structure Luma doesn't know: {}", refused);
}

bool DeviceRequirements::TurnOn(VkStructureType type, size_t offset)
{
   const VkBaseInStructure* const structure = FindInChain<VkBaseInStructure>(info.pNext, type);
   if (structure && GetFeature(structure, offset))
      return true;
   VkBaseOutStructure* writable = structure ? MakeWritable(type) : nullptr;
   if (structure && !writable)
      return false;
   if (!writable)
   {
      writable = reinterpret_cast<VkBaseOutStructure*>(copies.emplace_back(std::make_unique<std::byte[]>(GetDeviceStructure(type).size)).get());
      writable->sType = type;
      writable->pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(info.pNext));
      info.pNext = writable;
   }
   GetFeature(static_cast<void*>(writable), offset) = VK_TRUE;
   return true;
}

VkBaseOutStructure* DeviceRequirements::MakeWritable(VkStructureType type)
{
   // Those ahead of it point to the next one, so they're copied too
   for (auto* structure = static_cast<const VkBaseInStructure*>(info.pNext);; structure = structure->pNext)
   {
      if (!structure)
         return nullptr;
      if (GetDeviceStructure(structure->sType).size == 0)
      {
         if (!std::exchange(unknown_reported, true))
            Log::Warning("Vulkan: the structure Luma doesn't know in the game's features is VkStructureType {}", int32_t(structure->sType));
         return nullptr;
      }
      if (structure->sType == type)
         break;
   }
   VkBaseOutStructure* last = nullptr;
   for (auto* structure = static_cast<const VkBaseInStructure*>(info.pNext);; structure = structure->pNext)
   {
      const size_t size = GetDeviceStructure(structure->sType).size;
      auto* const copy = reinterpret_cast<VkBaseOutStructure*>(copies.emplace_back(std::make_unique<std::byte[]>(size)).get());
      std::memcpy(copy, structure, size);
      if (last)
         last->pNext = copy;
      else
         info.pNext = copy;
      last = copy;
      if (structure->sType == type)
         return copy;
   }
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
