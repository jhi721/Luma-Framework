#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <filesystem>

#include "Tracking/Vulkan/VulkanObjects.hpp"

namespace Luma {
namespace Trace {
namespace Stats {
namespace Vulkan {
// Per frame
enum class Counter : uint8_t
{
   Draws,
   Dispatches,
   TraceRays,
   Submits,
   CommandBuffers,
   SecondaryCommandBuffers,
   RenderPasses,
   DynamicRenderings,
   PipelineBinds,
   ShaderObjectBinds,
   SetBinds,
   DescriptorBufferOffsets,
   PushedDescriptors,
   PushConstants,
   SetWrites,
   RecordingThreads,
   Count,
};

void Add(Counter counter, uint64_t value = 1);

void RecordDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo& info);
void RecordSetLayout(const VkDescriptorSetLayoutCreateInfo& info);
void RecordPipelineLayout(const VkPipelineLayoutCreateInfo& info);
void RecordPipeline(const Tracking::Vulkan::Pipeline& pipeline, const VkGraphicsPipelineCreateInfo* info);
// A command buffer is recorded on this thread
void RecordBegin();

// Presenting thread
void CountFrame();
// Presenting thread; queues Luma/Dump/VulkanStats.json on a job and returns its path
std::filesystem::path Write();
bool HasData();
} // namespace Vulkan
} // namespace Stats
} // namespace Trace
} // namespace Luma
#endif
