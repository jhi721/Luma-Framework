#include "Handlers/Vulkan/VulkanDrawHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
void VKAPI_CALL DetourCmdPreprocessGeneratedCommandsEXT(VkCommandBuffer command_buffer, const VkGeneratedCommandsInfoEXT* info, VkCommandBuffer state)
{
   PassToHandler<&DeviceFunctions::CmdPreprocessGeneratedCommandsEXT, &Handlers::Vulkan::CmdPreprocessGeneratedCommandsEXT>(command_buffer, info, state);
}

void VKAPI_CALL DetourCmdExecuteGeneratedCommandsEXT(VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoEXT* info)
{
   PassToHandler<&DeviceFunctions::CmdExecuteGeneratedCommandsEXT, &Handlers::Vulkan::CmdExecuteGeneratedCommandsEXT>(command_buffer, preprocessed, info);
}

void VKAPI_CALL DetourCmdExecuteGeneratedCommandsNV(VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoNV* info)
{
   PassToHandler<&DeviceFunctions::CmdExecuteGeneratedCommandsNV, &Handlers::Vulkan::CmdExecuteGeneratedCommandsNV>(command_buffer, preprocessed, info);
}

void VKAPI_CALL DetourCmdDraw(VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance)
{
   PassToHandler<&DeviceFunctions::CmdDraw, &Handlers::Vulkan::CmdDraw>(command_buffer, count, instances, first, first_instance);
}

void VKAPI_CALL DetourCmdDrawIndexed(VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, int32_t vertex_offset, uint32_t first_instance)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndexed, &Handlers::Vulkan::CmdDrawIndexed>(command_buffer, count, instances, first, vertex_offset, first_instance);
}

void VKAPI_CALL DetourCmdDispatch(VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z)
{
   PassToHandler<&DeviceFunctions::CmdDispatch, &Handlers::Vulkan::CmdDispatch>(command_buffer, x, y, z);
}

void VKAPI_CALL DetourCmdDrawIndirect(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndirect, &Handlers::Vulkan::CmdDrawIndirect>(command_buffer, buffer, offset, draws, stride);
}

void VKAPI_CALL DetourCmdDrawIndexedIndirect(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndexedIndirect, &Handlers::Vulkan::CmdDrawIndexedIndirect>(command_buffer, buffer, offset, draws, stride);
}

void VKAPI_CALL DetourCmdDrawIndirectCount(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndirectCount, &Handlers::Vulkan::CmdDrawIndirectCount>(command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

void VKAPI_CALL DetourCmdDrawIndexedIndirectCount(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndexedIndirectCount, &Handlers::Vulkan::CmdDrawIndexedIndirectCount>(command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

void VKAPI_CALL DetourCmdDrawMultiEXT(VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawMultiEXT, &Handlers::Vulkan::CmdDrawMultiEXT>(command_buffer, draws, infos, instances, first_instance, stride);
}

void VKAPI_CALL DetourCmdDrawMultiIndexedEXT(VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawIndexedInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride, const int32_t* vertex_offset)
{
   PassToHandler<&DeviceFunctions::CmdDrawMultiIndexedEXT, &Handlers::Vulkan::CmdDrawMultiIndexedEXT>(command_buffer, draws, infos, instances, first_instance, stride, vertex_offset);
}

void VKAPI_CALL DetourCmdDrawIndirectByteCountEXT(VkCommandBuffer command_buffer, uint32_t instances, uint32_t first_instance, VkBuffer buffer, VkDeviceSize offset, uint32_t counter_offset, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndirectByteCountEXT, &Handlers::Vulkan::CmdDrawIndirectByteCountEXT>(command_buffer, instances, first_instance, buffer, offset, counter_offset, stride);
}

void VKAPI_CALL DetourCmdDrawMeshTasksEXT(VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z)
{
   PassToHandler<&DeviceFunctions::CmdDrawMeshTasksEXT, &Handlers::Vulkan::CmdDrawMeshTasksEXT>(command_buffer, x, y, z);
}

void VKAPI_CALL DetourCmdDrawMeshTasksIndirectEXT(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawMeshTasksIndirectEXT, &Handlers::Vulkan::CmdDrawMeshTasksIndirectEXT>(command_buffer, buffer, offset, draws, stride);
}

void VKAPI_CALL DetourCmdDrawMeshTasksIndirectCountEXT(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawMeshTasksIndirectCountEXT, &Handlers::Vulkan::CmdDrawMeshTasksIndirectCountEXT>(command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

void VKAPI_CALL DetourCmdDispatchBase(VkCommandBuffer command_buffer, uint32_t base_x, uint32_t base_y, uint32_t base_z, uint32_t x, uint32_t y, uint32_t z)
{
   PassToHandler<&DeviceFunctions::CmdDispatchBase, &Handlers::Vulkan::CmdDispatchBase>(command_buffer, base_x, base_y, base_z, x, y, z);
}

void VKAPI_CALL DetourCmdDispatchIndirect(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset)
{
   PassToHandler<&DeviceFunctions::CmdDispatchIndirect, &Handlers::Vulkan::CmdDispatchIndirect>(command_buffer, buffer, offset);
}

void VKAPI_CALL DetourCmdDrawMeshTasksNV(VkCommandBuffer command_buffer, uint32_t count, uint32_t first)
{
   PassToHandler<&DeviceFunctions::CmdDrawMeshTasksNV, &Handlers::Vulkan::CmdDrawMeshTasksNV>(command_buffer, count, first);
}

void VKAPI_CALL DetourCmdDrawMeshTasksIndirectNV(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawMeshTasksIndirectNV, &Handlers::Vulkan::CmdDrawMeshTasksIndirectNV>(command_buffer, buffer, offset, draws, stride);
}

void VKAPI_CALL DetourCmdDrawMeshTasksIndirectCountNV(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
   PassToHandler<&DeviceFunctions::CmdDrawMeshTasksIndirectCountNV, &Handlers::Vulkan::CmdDrawMeshTasksIndirectCountNV>(command_buffer, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

void VKAPI_CALL DetourCmdDrawIndirect2KHR(VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndirect2KHR, &Handlers::Vulkan::CmdDrawIndirect2KHR>(command_buffer, info);
}

void VKAPI_CALL DetourCmdDrawIndexedIndirect2KHR(VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndexedIndirect2KHR, &Handlers::Vulkan::CmdDrawIndexedIndirect2KHR>(command_buffer, info);
}

void VKAPI_CALL DetourCmdDrawIndirectCount2KHR(VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndirectCount2KHR, &Handlers::Vulkan::CmdDrawIndirectCount2KHR>(command_buffer, info);
}

void VKAPI_CALL DetourCmdDrawIndexedIndirectCount2KHR(VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdDrawIndexedIndirectCount2KHR, &Handlers::Vulkan::CmdDrawIndexedIndirectCount2KHR>(command_buffer, info);
}

void VKAPI_CALL DetourCmdDrawMeshTasksIndirect2EXT(VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdDrawMeshTasksIndirect2EXT, &Handlers::Vulkan::CmdDrawMeshTasksIndirect2EXT>(command_buffer, info);
}

void VKAPI_CALL DetourCmdDrawMeshTasksIndirectCount2EXT(VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdDrawMeshTasksIndirectCount2EXT, &Handlers::Vulkan::CmdDrawMeshTasksIndirectCount2EXT>(command_buffer, info);
}

void VKAPI_CALL DetourCmdDispatchIndirect2KHR(VkCommandBuffer command_buffer, const VkDispatchIndirect2InfoKHR* info)
{
   PassToHandler<&DeviceFunctions::CmdDispatchIndirect2KHR, &Handlers::Vulkan::CmdDispatchIndirect2KHR>(command_buffer, info);
}

void VKAPI_CALL DetourCmdTraceRaysKHR(VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit, const VkStridedDeviceAddressRegionKHR* callable, uint32_t width, uint32_t height, uint32_t depth)
{
   PassToHandler<&DeviceFunctions::CmdTraceRaysKHR, &Handlers::Vulkan::CmdTraceRaysKHR>(command_buffer, raygen, miss, hit, callable, width, height, depth);
}

void VKAPI_CALL DetourCmdTraceRaysIndirectKHR(VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit, const VkStridedDeviceAddressRegionKHR* callable, VkDeviceAddress size)
{
   PassToHandler<&DeviceFunctions::CmdTraceRaysIndirectKHR, &Handlers::Vulkan::CmdTraceRaysIndirectKHR>(command_buffer, raygen, miss, hit, callable, size);
}

void VKAPI_CALL DetourCmdTraceRaysIndirect2KHR(VkCommandBuffer command_buffer, VkDeviceAddress arguments)
{
   PassToHandler<&DeviceFunctions::CmdTraceRaysIndirect2KHR, &Handlers::Vulkan::CmdTraceRaysIndirect2KHR>(command_buffer, arguments);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
