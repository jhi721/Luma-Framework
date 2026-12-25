#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <vector>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

#include "Common/Device.hpp"

struct ID3D11Device;
struct ID3D12CommandQueue;

namespace Luma {
namespace Hooks {
namespace Vulkan {
struct DeviceDispatch;
} // namespace Vulkan
} // namespace Hooks

namespace Trace {
// GPU timestamps at every present while luma_perf measures. A frame is the span between two of them: it includes the time the GPU was
// idle when the game is CPU bound.
namespace GpuTimer {
struct Frames
{
   Device device; // Compared only: the presenting one
   std::vector<double> milliseconds;
   uint32_t disjoint = 0; // D3D11: frames whose clock changed, not in `milliseconds`
};

// Any thread. Frames come a few presents late.
void Start();
void Stop();
// Of the measurement since Start
Frames GetFrames();

// Presenting thread, at every present while needed: after Stop until the queries are released
bool IsNeeded();
void Mark(ID3D11Device* device);
void Mark(ID3D12CommandQueue* queue);
void Mark(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue);
// The device is about to be destroyed
void Release(const Hooks::Vulkan::DeviceDispatch& dispatch);
} // namespace GpuTimer
} // namespace Trace
} // namespace Luma
#endif
