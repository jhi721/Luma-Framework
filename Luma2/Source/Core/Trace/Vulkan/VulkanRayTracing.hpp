#pragma once

#if DEVELOPMENT
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "Trace/Vulkan/VulkanCapture.hpp"

// Ray tracing pipelines, only listed by the trace: their shaders are of no stage the shader database has, so they can't be replaced, dumped
// or read back
namespace Luma {
namespace Tracking {
namespace Vulkan {
struct RayTracingPipeline
{
   VkPipeline handle = VK_NULL_HANDLE;
   std::vector<Trace::Capture::Shader> shaders; // Named after their stage and entry point
};

// Of an operation that isn't done
struct DeferredPipelines
{
   std::vector<std::vector<Trace::Capture::Shader>> shaders;
   const VkPipeline* pipelines = nullptr; // The game's, written at its end
};
} // namespace Vulkan
} // namespace Tracking

namespace Trace {
namespace Vulkan {

void AddRayTracingPipelines(Objects& objects, VkDeferredOperationKHR operation, std::span<const VkRayTracingPipelineCreateInfoKHR> infos, const VkPipeline* pipelines);
// Of a deferred creation, whose pipelines are only there now
void FinishRayTracingPipelines(Objects& objects, VkDeferredOperationKHR operation);

void RecordTraceRays(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const char* name, const std::array<uint32_t, 3>& size, bool indirect);
} // namespace Vulkan
} // namespace Trace
} // namespace Luma
#endif
