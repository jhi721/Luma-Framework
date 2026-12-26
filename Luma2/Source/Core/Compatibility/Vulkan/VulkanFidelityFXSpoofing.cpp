#include "Compatibility/Vulkan/VulkanFidelityFXSpoofing.hpp"

#include <cstring>
#include <mutex>

#include <intrin.h>

#include "Compatibility/DXGI/DXGIFidelityFXSpoofing.hpp"
#include "Hooks/HookManager.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Log/Log.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

namespace Luma::Compatibility::FidelityFX::Spoofing::Vulkan {
namespace {
PFN_vkGetPhysicalDeviceProperties2 original_get_properties = nullptr;

void VKAPI_CALL HookGetPhysicalDeviceProperties2(VkPhysicalDevice physical_device, VkPhysicalDeviceProperties2* properties)
{
   original_get_properties(physical_device, properties);
   if (!properties || !IsTargetCaller(_ReturnAddress()))
      return;
   const auto* const found = Utils::Vulkan::FindInChain<VkPhysicalDeviceIDProperties>(properties->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES);
   if (!found) // It asks for the subgroups' sizes in the same way
      return;
   properties->properties.vendorID = VENDOR_ID_AMD;
   // The library remembers the last card by its LUID, which it uses for nothing else: another one makes it look again, and find the real card
   // when nothing is pretended
   auto* const id = const_cast<VkPhysicalDeviceIDProperties*>(found);
   LUID luid;
   static_assert(sizeof(luid) == sizeof(id->deviceLUID));
   std::memcpy(&luid, id->deviceLUID, sizeof(luid));
   const Asic asic = GetAsic();
   luid.HighPart ^= LONG(asic.family << 16 | asic.revision);
   std::memcpy(id->deviceLUID, &luid, sizeof(luid));
}
} // namespace

bool Init()
{
   static std::mutex mutex;
   std::scoped_lock lock(mutex);
   if (!original_get_properties)
   {
      const Hooks::Hook hook = Hooks::ExportHook(Hooks::Vulkan::MODULE, "vkGetPhysicalDeviceProperties2", &HookGetPhysicalDeviceProperties2, original_get_properties);
      Hooks::Declare({&hook, 1});
      Hooks::InstallPending();
   }
   if (original_get_properties && InitAsicQuery())
      return true;
   Log::Warning("SR: failed to install AMD spoofing hooks for FSR 4");
   return false;
}
} // namespace Luma::Compatibility::FidelityFX::Spoofing::Vulkan
