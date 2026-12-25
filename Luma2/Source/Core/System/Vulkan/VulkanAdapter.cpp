#include "System/Vulkan/VulkanAdapter.hpp"

#include <bit>
#include <cstring>
#include <memory>

#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace System {
namespace Vulkan {
std::optional<uint64_t> FindAdapterLuid(VkPhysicalDevice physical_device)
{
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(physical_device);
   if (!instance || !instance->get_instance_proc_addr)
      return std::nullopt;
   // Null on an older instance without its extension
   const char* const name = instance->api_version >= VK_API_VERSION_1_1 ? "vkGetPhysicalDeviceProperties2" : "vkGetPhysicalDeviceProperties2KHR";
   const auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(instance->get_instance_proc_addr(instance->instance, name));
   Hooks::Scope::Guard scope;
   if (!get_properties)
   {
      VkPhysicalDeviceProperties properties = {};
      instance->get_physical_device_properties(physical_device, &properties);
      return DXGI::FindAdapterLuid(properties.vendorID, properties.deviceID);
   }
   VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
   VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
   get_properties(physical_device, &properties);
   uint64_t luid = 0;
   static_assert(sizeof(luid) == sizeof(id.deviceLUID) && std::endian::native == std::endian::little);
   std::memcpy(&luid, id.deviceLUID, sizeof(luid));
   return id.deviceLUIDValid ? std::optional(luid) : std::nullopt;
}

std::optional<DXGI::VideoMemoryInfo> QueryVideoMemory(VkDevice device)
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   const std::optional<uint64_t> luid = dispatch ? FindAdapterLuid(dispatch->physical_device) : std::nullopt;
   return luid ? DXGI::QueryVideoMemory(*luid) : std::nullopt;
}
} // namespace Vulkan
} // namespace System
} // namespace Luma
