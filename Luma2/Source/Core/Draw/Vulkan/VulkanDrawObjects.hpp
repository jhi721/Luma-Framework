#pragma once

#include <cstdint>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Draw {
namespace Vulkan {
void OnCreateDevice(VkDevice device);
// Call it before anything of the device is released. Waits for the worker that is creating a pipeline, and keeps others from starting.
void StopJobs(const Hooks::Vulkan::DeviceDispatch& dispatch);
// While the device lives: the passes' pipelines
void OnDestroyDevice(const Hooks::Vulkan::DeviceDispatch& dispatch);
// Whether DispatchCompute has the pipeline of a pass without samplers of its own, or knows why there is none. False while the shader compiles or a worker
// makes the pipeline, which the first call asks for. DispatchCompute alone makes it at once: that takes a driver up to a few 100 ms.
bool PreparePipeline(const Hooks::Vulkan::DeviceDispatch& dispatch, uint64_t shader, bool linear_first);
// For the dev tools: its passes' pipelines
uint32_t GetPipelineCount(const Hooks::Vulkan::DeviceDispatch& dispatch);
} // namespace Vulkan
} // namespace Draw
} // namespace Luma
