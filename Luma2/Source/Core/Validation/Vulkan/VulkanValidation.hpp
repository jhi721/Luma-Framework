#pragma once

#include <string_view>
#include <vector>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// The Khronos validation layer (Vulkan SDK), asked for with the instance. Its messages go to Luma's log.
namespace Luma {
namespace Validation {
namespace Vulkan {
// An instance's create info with the layer added, when it's wanted and installed. Points into the given one and into itself: use it only
// during the create call.
class LayerRequest
{
public:
   LayerRequest(const VkInstanceCreateInfo& game_info, PFN_vkGetInstanceProcAddr next_gipa);
   LayerRequest(const LayerRequest&) = delete;
   LayerRequest& operator=(const LayerRequest&) = delete;

   // Null if there is nothing to add
   const VkInstanceCreateInfo* Get() const { return layers.empty() ? nullptr : &info; }

private:
   VkInstanceCreateInfo info = {};
   VkValidationFeaturesEXT features = {};
   std::vector<const char*> layers;
   std::vector<const char*> extensions;
};

// Luma is a layer itself: the loader has built the chain by then
void ReportNoLayer();
// After an instance was created with a LayerRequest
void WatchInstance(VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa);
// After any instance was created, for what a lost device's report says of an address (Validation::WantsDred)
void WatchAddresses(VkInstance instance, PFN_vkGetInstanceProcAddr next_gipa);
// While the instance lives
void StopWatchingInstance(VkInstance instance);

// ---- Lost device (Validation::WantsDred) ----

// A device was created: its faults are reported from here on
void WatchDevice(VkDevice device);
// A pass of Luma's was recorded in the command buffer: its last commands were
void RecordPass(VkCommandBuffer command_buffer, std::string_view name);
// The game's name of an object (VK_EXT_debug_utils)
void NameObject(const VkDebugUtilsObjectNameInfoEXT& info);
// A command buffer was freed: its handle can be another's
void ForgetName(VkCommandBuffer command_buffer);
// Where a buffer is, and that it's gone: for a driver that doesn't tell (BufferAddresses)
void BindBuffer(VkBuffer buffer, VkDeviceAddress address, VkDeviceSize size);
void UnbindBuffer(VkBuffer buffer, VkDeviceAddress address);
// `function` returned VK_ERROR_DEVICE_LOST. When it's on: the driver's report of the fault (VK_EXT_device_fault) with the objects at its addresses
// (VK_EXT_device_address_binding_report), how far each queue got (Progress) and Luma's last passes. Once per process, any thread.
void ReportDeviceLost(const Hooks::Vulkan::DeviceDispatch& dispatch, std::string_view function);
} // namespace Vulkan
} // namespace Validation
} // namespace Luma
