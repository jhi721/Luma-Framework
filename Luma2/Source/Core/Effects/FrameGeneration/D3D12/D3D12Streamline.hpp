#pragma once

#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/StreamlineRuntime.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace Streamline {
// For the process: re-setting a device is refused.
// Keeps the device alive; succeeds again for that device, fails for another or after a failed start.
bool Start(ID3D12Device* device);
std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(const SwapchainRequest& request);
} // namespace Streamline
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
#endif
