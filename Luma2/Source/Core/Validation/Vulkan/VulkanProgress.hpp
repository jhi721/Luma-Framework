#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Validation/Vulkan/VulkanLostDevice.hpp"

// How far the GPU got in each command buffer, the game's and Luma's, for the report of a lost device: ahead of every draw, dispatch, copy, clear
// and pass, VK_AMD_buffer_marker writes its number once all before it is done, and again once the GPU's front end gets there. The extension isn't
// AMD's alone (NVIDIA has it too), and it's the one way that works inside of render passes and leaves its values in the CPU's memory.
// Only with Validation::WantsDred: DeviceDispatch::functions are redirected then, and untouched otherwise.
namespace Luma {
namespace Validation {
namespace Vulkan {
namespace Progress {
// After Tracking::Vulkan::Splits', ahead of all that copies the device's functions
void OnCreateDevice(VkDevice device);
// After everything that calls them
void OnDestroyDevice(const Hooks::Vulkan::DeviceDispatch& dispatch);
// Luma's last operations on the command buffer, those without a name yet, were this pass
void NamePass(VkCommandBuffer command_buffer, std::string_view name);
// Lines for the log: how far each queue got, or why that isn't known
std::vector<std::string> Describe(const Hooks::Vulkan::DeviceDispatch& dispatch, const LostDevice::GetName& get_name);
} // namespace Progress
} // namespace Vulkan
} // namespace Validation
} // namespace Luma
