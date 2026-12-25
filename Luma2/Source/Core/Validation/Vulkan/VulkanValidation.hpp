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
// While the instance lives
void StopWatchingInstance(VkInstance instance);

// ---- Lost device (Validation::WantsDred) ----

// A device was created: its faults are reported from here on
void WatchDevice(VkDevice device);
// A pass of Luma's was recorded, in any command buffer
void RecordPass(std::string_view name);
// `function` returned VK_ERROR_DEVICE_LOST: the driver's report of the fault (VK_EXT_device_fault) and Luma's last passes when it's on. Once per
// process, any thread.
void ReportDeviceLost(const Hooks::Vulkan::DeviceDispatch& dispatch, std::string_view function);
} // namespace Vulkan
} // namespace Validation
} // namespace Luma
