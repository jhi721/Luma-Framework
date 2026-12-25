#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Where the buffers are, for the report of a lost device. AMD's driver has VK_EXT_device_address_binding_report, but tells of images alone (as
// their memory) and never of a buffer: each one is made with an address then (vkGetBufferDeviceAddress), and Luma asks for it.
// Only with Validation::WantsDred on such a device: DeviceDispatch::functions are redirected then, and untouched otherwise.
namespace Luma {
namespace Validation {
namespace Vulkan {
namespace BufferAddresses {
// The device needs bufferDeviceAddress for it
bool IsNeeded(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance_dispatch);
// Ahead of the first buffer, and of all that copies the device's functions to make some for the game or Luma's passes
void OnCreateDevice(VkDevice device);
// After everything that calls them
void OnDestroyDevice(VkDevice device);
} // namespace BufferAddresses
} // namespace Vulkan
} // namespace Validation
} // namespace Luma
