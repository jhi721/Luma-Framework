#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Draw {
namespace Vulkan {
void OnCreateDevice(VkDevice device);
// While the device lives: the passes' pipelines
void OnDestroyDevice(const Hooks::Vulkan::DeviceDispatch& dispatch);
// For the dev tools: its passes' pipelines
uint32_t GetPipelineCount(const Hooks::Vulkan::DeviceDispatch& dispatch);
} // namespace Vulkan
} // namespace Draw
} // namespace Luma
