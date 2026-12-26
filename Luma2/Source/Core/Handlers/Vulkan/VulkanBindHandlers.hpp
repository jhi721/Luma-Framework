#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanBindHooks.cpp: pipelines, shader objects and descriptors

namespace Luma {
namespace Handlers {
namespace Vulkan {
void CmdBindPipeline(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline);
void CmdBindShadersEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, const VkShaderStageFlagBits* stages, const VkShaderEXT* shaders);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
