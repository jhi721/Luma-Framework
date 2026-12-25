#pragma once

#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/DlssG.hpp"
#include "Effects/FrameGeneration/Reflex.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace DlssG {
struct State : FG::DlssG::State
{
   IDXGISwapChain1* swapchain = nullptr;
   DXGI_SWAP_CHAIN_DESC1 desc = {};
};

std::optional<Capabilities> Load(State& state, ID3D12Device* device);
bool Unload(State& state);
std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain(State& state, const SwapchainRequest& request);
bool TagFrame(State& state, Reflex::State& reflex, const FrameInputs& inputs, uint64_t frame_id);
bool Suspend(State& state);
// The swapchain's, null without one
HWND GetWindow(const State& state);
} // namespace DlssG
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
