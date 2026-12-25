#include "Effects/FrameGeneration/D3D12/D3D12DlssG.hpp"

#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
#include <algorithm>

#include "Effects/FrameGeneration/D3D12/D3D12Streamline.hpp"
#endif

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace DlssG {
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
namespace {
bool IsOutputSized(const DXGI_SWAP_CHAIN_DESC1& swapchain, const D3D12_RESOURCE_DESC& resource)
{
   return swapchain.Width == resource.Width && swapchain.Height == resource.Height;
}
} // namespace
#endif

std::optional<Capabilities> Load([[maybe_unused]] State& state, [[maybe_unused]] ID3D12Device* device)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   if (Streamline::Start(device) && FG::DlssG::Load(state))
      return state.capabilities;
#endif
   return std::nullopt;
}

bool Unload(State& state)
{
   // Streamline stays initialized
   if (!FG::DlssG::TurnOff(state))
      return false;
   state = {};
   return true;
}

std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT> CreateSwapchain([[maybe_unused]] State& state, [[maybe_unused]] const SwapchainRequest& request)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   auto swapchain = Streamline::CreateSwapchain(request);
   if (!swapchain)
      return swapchain;
   state.swapchain = swapchain->Get();
   state.swapchain->GetDesc1(&state.desc);
   FG::DlssG::UpdateCapabilities(state);
   return swapchain;
#else
   return std::unexpected(E_NOTIMPL);
#endif
}

bool TagFrame([[maybe_unused]] State& state, [[maybe_unused]] Reflex::State& reflex, [[maybe_unused]] const FrameInputs& inputs,
   [[maybe_unused]] uint64_t frame_id)
{
#if defined(LUMA_USE_STREAMLINE) && LUMA_USE_STREAMLINE
   const sl::FrameToken* token = Reflex::GetFrameToken(reflex, frame_id);
   if (!token)
   {
      state.idle_reason = "no Streamline frame token";
      return false;
   }
   const FrameConstants& frame = inputs.constants;
   if (state.desc.Width == 0)
      state.swapchain->GetDesc1(&state.desc);
   const bool valid = FG::DlssG::SetConstants(state, *token, frame, inputs.depth && inputs.motion_vectors, {state.desc.Width, state.desc.Height});

   const D3D12_RESOURCE_DESC depth = valid ? inputs.depth->GetDesc() : D3D12_RESOURCE_DESC{};
   const D3D12_RESOURCE_DESC motion = valid ? inputs.motion_vectors->GetDesc() : D3D12_RESOURCE_DESC{};
   const D3D12_RESOURCE_DESC hudless = valid && inputs.hudless ? inputs.hudless->GetDesc() : D3D12_RESOURCE_DESC{};
   const D3D12_RESOURCE_DESC ui = valid && inputs.ui ? inputs.ui->GetDesc() : D3D12_RESOURCE_DESC{};
   const bool use_hudless = IsOutputSized(state.desc, hudless) && state.desc.Format == hudless.Format;
   const bool use_ui = use_hudless && IsOutputSized(state.desc, ui) && GetOptions().ui_premultiplied_alpha && ui.Format != DXGI_FORMAT_R10G10B10A2_UNORM;
   const sl::Extent depth_extent{0, 0, std::min(uint32_t(depth.Width), frame.render_size.x), std::min(depth.Height, frame.render_size.y)};
   const sl::Extent motion_extent{0, 0, std::min(uint32_t(motion.Width), frame.render_size.x), std::min(motion.Height, frame.render_size.y)};
   const sl::Extent output_extent{0, 0, state.desc.Width, state.desc.Height};
   constexpr auto UNTIL_PRESENT = sl::ResourceLifecycle::eValidUntilPresent;
   sl::Resource depth_resource{sl::ResourceType::eTex2d, inputs.depth, uint32_t(inputs.states.depth)};
   sl::Resource motion_resource{sl::ResourceType::eTex2d, inputs.motion_vectors, uint32_t(inputs.states.motion_vectors)};
   sl::Resource hudless_resource{sl::ResourceType::eTex2d, inputs.hudless, uint32_t(inputs.states.hudless)};
   sl::Resource ui_resource{sl::ResourceType::eTex2d, inputs.ui, uint32_t(inputs.states.ui)};
   const sl::ResourceTag tags[] = {
      {valid ? &depth_resource : nullptr, sl::kBufferTypeDepth, UNTIL_PRESENT, &depth_extent},
      {valid ? &motion_resource : nullptr, sl::kBufferTypeMotionVectors, UNTIL_PRESENT, &motion_extent},
      {use_hudless ? &hudless_resource : nullptr, sl::kBufferTypeHUDLessColor, UNTIL_PRESENT, &output_extent},
      {use_ui ? &ui_resource : nullptr, sl::kBufferTypeUIColorAndAlpha, UNTIL_PRESENT, &output_extent},
   };
   if (valid)
      state.recompose_ui = use_ui;
   return FG::DlssG::SetTags(state, *token, tags, inputs.command_list, valid);
#else
   return false;
#endif
}

bool Suspend(State& state)
{
   if (!FG::DlssG::Configure(state, {}))
      return false;
   state.desc = {};
   state.reset = true;
   return true;
}

HWND GetWindow(const State& state)
{
   HWND window = nullptr;
   if (state.swapchain)
      state.swapchain->GetHwnd(&window);
   return window;
}
} // namespace DlssG
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
