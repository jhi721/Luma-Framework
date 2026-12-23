#pragma once

#include <memory>

#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
// Frame generation of 32-bit games, for their D3D11 proxy: FSR and DLSS run in the x64 helper (FGBridgeProtocol.hpp), and its swapchain
// shows and paces the frames in the game's process. Frames are presented without generated ones while the helper starts, and once it failed.
namespace BridgeFG {
class Output;

struct State
{
   Type type = Type::FsrFg; // FSR FG once DLSS-G failed to start with Provider::Auto
   Capabilities capabilities;
   std::shared_ptr<Output> output; // Shared with its swapchain, which ends its threads
};

std::optional<Capabilities> Load(State& state, ID3D12Device* device);
std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(State& state, const SwapchainRequest& request);
// Copies the inputs with the frame's command list. False if nothing is generated from this frame.
bool TagFrame(State& state, const Config& config, const FrameInputs& inputs);
bool Suspend(State& state);
// Of the last present, the rendered one included
uint32_t GetPresentedFrames(const State& state);
} // namespace BridgeFG
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
