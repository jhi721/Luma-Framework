#include <intrin.h>

#include "Handlers/Vulkan/VulkanShaderHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
VkResult VKAPI_CALL DetourCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* allocator, VkShaderModule* module)
{
   return PassToHandler<&DeviceFunctions::CreateShaderModule, &Handlers::Vulkan::CreateShaderModule>(device, info, allocator, module);
}

void VKAPI_CALL DetourDestroyShaderModule(VkDevice device, VkShaderModule module, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyShaderModule, &Handlers::Vulkan::PreDestroyShaderModule>(device, module, allocator);
}

void VKAPI_CALL DetourGetShaderModuleCreateInfoIdentifierEXT(VkDevice device, const VkShaderModuleCreateInfo* info, VkShaderModuleIdentifierEXT* identifier)
{
   PassToHandler<&DeviceFunctions::GetShaderModuleCreateInfoIdentifierEXT, &Handlers::Vulkan::GetShaderModuleCreateInfoIdentifierEXT>(device, info, identifier);
}

VkResult VKAPI_CALL DetourCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   const void* const caller = _ReturnAddress(); // The game's, only here
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   if (Scope::IsActive())
      return dispatch->functions.CreateGraphicsPipelines(device, cache, count, infos, allocator, pipelines);
   return Handlers::Vulkan::CreateGraphicsPipelines(*dispatch, device, cache, count, infos, allocator, pipelines, caller);
}

VkResult VKAPI_CALL DetourCreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* infos,
   const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   const void* const caller = _ReturnAddress(); // The game's, only here
   const DeviceDispatch* const dispatch = FindDeviceCached(device);
   if (!dispatch)
      return VK_ERROR_DEVICE_LOST;
   if (Scope::IsActive())
      return dispatch->functions.CreateComputePipelines(device, cache, count, infos, allocator, pipelines);
   return Handlers::Vulkan::CreateComputePipelines(*dispatch, device, cache, count, infos, allocator, pipelines, caller);
}

void VKAPI_CALL DetourDestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyPipeline, &Handlers::Vulkan::PreDestroyPipeline>(device, pipeline, allocator);
}

VkResult VKAPI_CALL DetourCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkDescriptorSetLayout* layout)
{
   return PassToHandler<&DeviceFunctions::CreateDescriptorSetLayout, &Handlers::Vulkan::CreateDescriptorSetLayout>(device, info, allocator, layout);
}

void VKAPI_CALL DetourDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyDescriptorSetLayout, &Handlers::Vulkan::PreDestroyDescriptorSetLayout>(device, layout, allocator);
}

VkResult VKAPI_CALL DetourCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkPipelineLayout* layout)
{
   return HandleAfter<&DeviceFunctions::CreatePipelineLayout, &Handlers::Vulkan::PostCreatePipelineLayout>(device, info, allocator, layout);
}

void VKAPI_CALL DetourDestroyPipelineLayout(VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyPipelineLayout, &Handlers::Vulkan::PreDestroyPipelineLayout>(device, layout, allocator);
}

VkResult VKAPI_CALL DetourCreateShadersEXT(VkDevice device, uint32_t count, const VkShaderCreateInfoEXT* infos, const VkAllocationCallbacks* allocator, VkShaderEXT* shaders)
{
   return PassToHandler<&DeviceFunctions::CreateShadersEXT, &Handlers::Vulkan::CreateShadersEXT>(device, count, infos, allocator, shaders);
}

void VKAPI_CALL DetourDestroyShaderEXT(VkDevice device, VkShaderEXT shader, const VkAllocationCallbacks* allocator)
{
   HandleBefore<&DeviceFunctions::DestroyShaderEXT, &Handlers::Vulkan::PreDestroyShaderEXT>(device, shader, allocator);
}

VkResult VKAPI_CALL DetourCreateRayTracingPipelinesKHR(VkDevice device, VkDeferredOperationKHR operation, VkPipelineCache cache, uint32_t count,
   const VkRayTracingPipelineCreateInfoKHR* infos, const VkAllocationCallbacks* allocator, VkPipeline* pipelines)
{
   return PassToHandler<&DeviceFunctions::CreateRayTracingPipelinesKHR, &Handlers::Vulkan::CreateRayTracingPipelinesKHR>(device, operation, cache, count, infos, allocator, pipelines);
}

VkResult VKAPI_CALL DetourGetDeferredOperationResultKHR(VkDevice device, VkDeferredOperationKHR operation)
{
   return PassToHandler<&DeviceFunctions::GetDeferredOperationResultKHR, &Handlers::Vulkan::GetDeferredOperationResultKHR>(device, operation);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
