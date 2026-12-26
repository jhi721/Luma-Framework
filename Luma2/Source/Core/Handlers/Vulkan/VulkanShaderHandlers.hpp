#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanShaderHooks.cpp: shader modules and objects, pipelines and their layouts

namespace Luma {
namespace Handlers {
namespace Vulkan {
VkResult CreateShaderModule(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* allocator, VkShaderModule* module);
bool PreDestroyShaderModule(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkShaderModule module, const VkAllocationCallbacks* allocator);
void GetShaderModuleCreateInfoIdentifierEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkShaderModuleCreateInfo* info, VkShaderModuleIdentifierEXT* identifier);
VkResult CreateGraphicsPipelines(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines, const void* caller);
VkResult CreateComputePipelines(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines, const void* caller);
bool PreDestroyPipeline(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* allocator);
VkResult CreateDescriptorSetLayout(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkDescriptorSetLayoutCreateInfo* info, const VkAllocationCallbacks* allocator,
   VkDescriptorSetLayout* layout);
bool PreDestroyDescriptorSetLayout(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator);
void PostCreatePipelineLayout(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, const VkPipelineLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkPipelineLayout* layout);
bool PreDestroyPipelineLayout(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks* allocator);
VkResult CreateShadersEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, uint32_t count, const VkShaderCreateInfoEXT* infos, const VkAllocationCallbacks* allocator,
   VkShaderEXT* shaders);
void PreDestroyShaderEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkShaderEXT shader, const VkAllocationCallbacks* allocator);
VkResult CreateRayTracingPipelinesKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDeferredOperationKHR operation, VkPipelineCache cache, uint32_t count,
   const VkRayTracingPipelineCreateInfoKHR* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines);
VkResult GetDeferredOperationResultKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkDevice device, VkDeferredOperationKHR operation);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
