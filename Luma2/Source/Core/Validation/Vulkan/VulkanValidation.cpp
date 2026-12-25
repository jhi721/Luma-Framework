#include "Validation/Vulkan/VulkanValidation.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <format>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Utils/Vulkan/VulkanLayers.hpp"
#include "Validation/Validation.hpp"

namespace Luma {
namespace Validation {
namespace Vulkan {
namespace {
constexpr const char* LAYER = "VK_LAYER_KHRONOS_validation";
// The first errors, with who called: the log has each kind's text a few times anyway
constexpr uint32_t MAX_STACKS = 64;

struct Messenger
{
   VkDebugUtilsMessengerEXT handle = VK_NULL_HANDLE;
   PFN_vkDestroyDebugUtilsMessengerEXT destroy = nullptr;
};

// Luma's passes a lost device's report names
constexpr size_t MAX_PASSES = 16;

std::atomic<bool> records_passes = false;
std::mutex passes_mutex; // Never held with another lock
std::array<std::string, MAX_PASSES> passes; // A ring
size_t pass_count = 0;

std::string_view GetName(VkDeviceFaultAddressTypeEXT type)
{
   switch (type)
   {
   case VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT: return "invalid read at";
   case VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT: return "invalid write at";
   case VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT: return "invalid execution at";
   case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT: return "instruction pointer";
   case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT: return "invalid instruction pointer";
   case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT: return "faulting instruction pointer";
   default: return "address";
   }
}

void LogFault(const Hooks::Vulkan::DeviceDispatch& dispatch)
{
   const PFN_vkGetDeviceFaultInfoEXT get_info = dispatch.functions.GetDeviceFaultInfoEXT;
   VkDeviceFaultCountsEXT counts = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
   if (const VkResult result = get_info(dispatch.device, &counts, nullptr); result < VK_SUCCESS)
   {
      Log::Error("Vulkan fault: the driver has no report ({})", int(result));
      return;
   }
   std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
   std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
   counts.vendorBinarySize = 0;
   VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addresses.data(), .pVendorInfos = vendor.data()};
   if (const VkResult result = get_info(dispatch.device, &counts, &info); result < VK_SUCCESS)
   {
      Log::Error("Vulkan fault: the driver has no report ({})", int(result));
      return;
   }
   Log::Error("Vulkan fault: {}", info.description[0] ? info.description : "the driver doesn't describe it");
   addresses.resize(std::min<size_t>(addresses.size(), counts.addressInfoCount));
   vendor.resize(std::min<size_t>(vendor.size(), counts.vendorInfoCount));
   for (const VkDeviceFaultAddressInfoEXT& address : addresses)
      Log::Error("Vulkan fault: {} 0x{:X} (within 0x{:X})", GetName(address.addressType), address.reportedAddress, address.addressPrecision);
   if (addresses.empty())
      Log::Error("Vulkan fault: no page fault");
   for (const VkDeviceFaultVendorInfoEXT& entry : vendor)
      Log::Error("Vulkan fault: {} (code 0x{:X}, data 0x{:X})", entry.description, entry.vendorFaultCode, entry.vendorFaultData);
}

std::mutex mutex; // Never held with another lock
std::unordered_map<VkInstance, Messenger> messengers;

VkBool32 VKAPI_CALL OnMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   const bool is_error = severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
   Report(Api::Vulkan, is_error ? Severity::Error : Severity::Warning, data->messageIdNumber,
      std::format("{}: {}", data->pMessageIdName ? data->pMessageIdName : "", data->pMessage ? data->pMessage : ""));
   if (static std::atomic<uint32_t> stacks = 0; is_error && stacks.load(std::memory_order_relaxed) < MAX_STACKS && stacks.fetch_add(1, std::memory_order_relaxed) < MAX_STACKS)
      Log::Error("Vulkan validation #{} on thread {} came from {}", data->messageIdNumber, GetCurrentThreadId(), DescribeStack());
   return VK_FALSE; // The call goes on
}
} // namespace

LayerRequest::LayerRequest(const VkInstanceCreateInfo& game_info, PFN_vkGetInstanceProcAddr next_gipa) : info(game_info)
{
   if (!next_gipa || (!WantsDebugLayer() && !WantsGpuValidation()))
      return;
   if (!Utils::Vulkan::HasLayer(next_gipa, LAYER))
   {
      Log::Warning("Vulkan: the debug layer isn't installed ({}, from the Vulkan SDK)", LAYER);
      return;
   }
   const auto add = [](std::vector<const char*>& names, const char* const* game_names, uint32_t count, const char* added) {
      names.assign(game_names, game_names + count);
      if (std::ranges::none_of(names, [added](const char* name) { return std::string_view(name) == added; }))
         names.push_back(added);
   };
   add(layers, game_info.ppEnabledLayerNames, game_info.enabledLayerCount, LAYER);
   add(extensions, game_info.ppEnabledExtensionNames, game_info.enabledExtensionCount, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
   if (WantsGpuValidation())
   {
      static constexpr VkValidationFeatureEnableEXT ENABLED[] = {VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT};
      features = {.sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT, .pNext = game_info.pNext, .enabledValidationFeatureCount = 1, .pEnabledValidationFeatures = ENABLED};
      info.pNext = &features;
      extensions.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
   }
   info.enabledLayerCount = uint32_t(layers.size());
   info.ppEnabledLayerNames = layers.data();
   info.enabledExtensionCount = uint32_t(extensions.size());
   info.ppEnabledExtensionNames = extensions.data();
}

void ReportNoLayer()
{
   if (WantsDebugLayer() || WantsGpuValidation())
      Log::Warning("Vulkan: Luma runs as a Vulkan layer, which can't add the debug layer: set VK_INSTANCE_LAYERS={} or use the Vulkan Configurator", LAYER);
}

void WatchInstance(VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa)
{
   const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(next_gipa(instance, "vkCreateDebugUtilsMessengerEXT"));
   Messenger messenger = {.destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(next_gipa(instance, "vkDestroyDebugUtilsMessengerEXT"))};
   const VkDebugUtilsMessengerCreateInfoEXT messenger_info = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
      .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
      .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
      .pfnUserCallback = &OnMessage};
   if (!create || !messenger.destroy || create(instance, &messenger_info, nullptr, &messenger.handle) != VK_SUCCESS)
   {
      Log::Warning("Vulkan: the debug layer is on, but its messages can't be read");
      return;
   }
   SetActiveLayers(true, WantsGpuValidation());
   Log::Info("Vulkan: instance {} has the debug layer{}, its messages are logged", static_cast<void*>(instance), WantsGpuValidation() ? " with GPU validation" : "");
   std::scoped_lock lock(mutex);
   messengers[instance] = messenger;
}

void StopWatchingInstance(VkInstance instance)
{
   Messenger messenger;
   {
      std::scoped_lock lock(mutex);
      const auto it = messengers.find(instance);
      if (it == messengers.end())
         return;
      messenger = it->second;
      messengers.erase(it);
   }
   messenger.destroy(instance, messenger.handle, nullptr);
}

void WatchDevice(VkDevice device)
{
   if (!WantsDred())
      return;
   records_passes = true;
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (dispatch && std::ranges::contains(dispatch->creation.extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME))
      Log::Info("Vulkan: fault reports turned on (the driver's and Luma's last passes are logged if the device is lost)");
}

void RecordPass(std::string_view name)
{
   if (!records_passes.load(std::memory_order_relaxed))
      return;
   std::scoped_lock lock(passes_mutex);
   passes[pass_count++ % MAX_PASSES] = name;
}

void ReportDeviceLost(const Hooks::Vulkan::DeviceDispatch& dispatch, std::string_view function)
{
   static std::atomic<bool> reported = false;
   if (reported.exchange(true))
      return;
   Hooks::Scope::Guard scope;
   Log::Error("Vulkan: device {} was lost ({})", static_cast<void*>(dispatch.device), function);
   if (!records_passes)
   {
      Log::Error("Vulkan: no fault report for it (Development > Validation > Device Removed Extended Data asks for it from the next start)");
      return;
   }
   if (dispatch.functions.GetDeviceFaultInfoEXT && std::ranges::contains(dispatch.creation.extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME))
      LogFault(dispatch);
   else
      Log::Error("Vulkan fault: the device has no VK_EXT_device_fault");
   std::string names;
   {
      std::scoped_lock lock(passes_mutex);
      for (size_t i = pass_count - std::min(pass_count, MAX_PASSES); i < pass_count; i++)
         names += std::format("{}{}", names.empty() ? "" : ", ", passes[i % MAX_PASSES]);
   }
   Log::Error("Vulkan fault: Luma's passes recorded last, the newest at the end: {}", names.empty() ? "none" : names);
}
} // namespace Vulkan
} // namespace Validation
} // namespace Luma
