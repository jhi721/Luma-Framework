#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <string>

#include "Trace/FrameCapture.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"

namespace Luma {
namespace Trace {
namespace Vulkan {
using namespace Tracking::Vulkan;

// The trace's names of a state
std::string DescribeBlend(const BlendTarget& target);
uint32_t GetTopology(const FixedState& state); // D3D_PRIMITIVE_TOPOLOGY
Capture::Rasterizer DescribeRasterizer(const FixedState& state);
Capture::DepthStencil DescribeDepthStencil(const FixedState& state);
} // namespace Vulkan
} // namespace Trace
} // namespace Luma
#endif
