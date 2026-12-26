#pragma once

#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Of VulkanDrawHooks.cpp: draws, dispatches and rays

namespace Luma {
namespace Handlers {
namespace Vulkan {
void CmdPreprocessGeneratedCommandsEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkGeneratedCommandsInfoEXT* info, VkCommandBuffer state);
void CmdExecuteGeneratedCommandsEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoEXT* info);
void CmdExecuteGeneratedCommandsNV(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 preprocessed, const VkGeneratedCommandsInfoNV* info);
void CmdDraw(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance);
void CmdDrawIndexed(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t instances, uint32_t first, int32_t vertex_offset, uint32_t first_instance);
void CmdDispatch(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z);
void CmdDrawIndirect(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride);
void CmdDrawIndexedIndirect(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride);
void CmdDrawIndirectCount(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride);
void CmdDrawIndexedIndirectCount(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride);
void CmdDrawMultiEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride);
void CmdDrawMultiIndexedEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t draws, const VkMultiDrawIndexedInfoEXT* infos, uint32_t instances, uint32_t first_instance, uint32_t stride, const int32_t* vertex_offset);
void CmdDrawIndirectByteCountEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t instances, uint32_t first_instance, VkBuffer buffer, VkDeviceSize offset, uint32_t counter_offset, uint32_t stride);
void CmdDrawMeshTasksEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t x, uint32_t y, uint32_t z);
void CmdDrawMeshTasksIndirectEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride);
void CmdDrawMeshTasksIndirectCountEXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride);
void CmdDispatchBase(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t base_x, uint32_t base_y, uint32_t base_z, uint32_t x, uint32_t y, uint32_t z);
void CmdDispatchIndirect(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset);
void CmdDrawMeshTasksNV(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t count, uint32_t first);
void CmdDrawMeshTasksIndirectNV(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride);
void CmdDrawMeshTasksIndirectCountNV(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride);
void CmdDrawIndirect2KHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info);
void CmdDrawIndexedIndirect2KHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info);
void CmdDrawIndirectCount2KHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info);
void CmdDrawIndexedIndirectCount2KHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info);
void CmdDrawMeshTasksIndirect2EXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirect2InfoKHR* info);
void CmdDrawMeshTasksIndirectCount2EXT(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDrawIndirectCount2InfoKHR* info);
void CmdDispatchIndirect2KHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkDispatchIndirect2InfoKHR* info);
void CmdTraceRaysKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit, const VkStridedDeviceAddressRegionKHR* callable, uint32_t width, uint32_t height, uint32_t depth);
void CmdTraceRaysIndirectKHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const VkStridedDeviceAddressRegionKHR* raygen, const VkStridedDeviceAddressRegionKHR* miss, const VkStridedDeviceAddressRegionKHR* hit, const VkStridedDeviceAddressRegionKHR* callable, VkDeviceAddress size);
void CmdTraceRaysIndirect2KHR(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkDeviceAddress arguments);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
