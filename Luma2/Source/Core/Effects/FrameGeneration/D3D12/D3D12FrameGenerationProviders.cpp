#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationProviders.hpp"

#include <algorithm>

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace Providers {
std::optional<Capabilities> Load(NoProvider&, ID3D12Device*)
{
   return std::nullopt;
}

SwapchainResult CreateSwapchain(NoProvider&, const SwapchainRequest&)
{
   return std::unexpected(E_NOINTERFACE);
}

bool BeginFrame(NoProvider&, const FrameRequest&)
{
   return false;
}

PresentResult EndFrame(NoProvider&, uint64_t)
{
   return {};
}

bool Suspend(NoProvider&) { return true; }

bool Unload(NoProvider&) { return true; }

const Capabilities& GetCapabilities(const NoProvider& provider)
{
   return provider.capabilities;
}

std::optional<Capabilities> Load(DlssProvider& provider, ID3D12Device* device)
{
   const auto capabilities = DlssG::Load(provider.state, device);
   if (!capabilities || !Reflex::Load(provider.reflex))
      return std::nullopt;
   return capabilities;
}

SwapchainResult CreateSwapchain(DlssProvider& provider, const SwapchainRequest& request)
{
   return DlssG::CreateSwapchain(provider.state, request);
}

bool BeginFrame(DlssProvider& provider, const FrameRequest& frame)
{
   const bool reflex_failed = !Reflex::SetMode(provider.reflex, frame.low_latency);
   const bool generate = frame.config.generate && !reflex_failed;
   const FrameInputs tags = generate ? frame.inputs : FrameInputs{};
   const bool tagged = DlssG::TagFrame(provider.state, provider.reflex, tags, frame.frame_id);
   // Coordinator policy takes precedence over a tagging error or a latency failure.
   if (frame.idle_reason)
      provider.state.idle_reason = frame.idle_reason;
   else if (reflex_failed)
      provider.state.idle_reason = "Reflex couldn't be turned on";
   Config config = frame.config;
   config.generate = tagged && generate;
   config = FG::DlssG::ConfigureFrame(provider.state, config);
   provider.rendered_interval_ms = config.GetRenderedIntervalMs();
   Reflex::MarkPresentStart(provider.reflex, frame.frame_id);
   return config.generate;
}

PresentResult EndFrame(DlssProvider& provider, uint64_t frame_id)
{
   Reflex::MarkPresentEnd(provider.reflex, frame_id);
   const auto status = FG::DlssG::GetPresentStatus(provider.state);
   FG::DlssG::LogGenerating(provider.state, status, DlssG::GetWindow(provider.state));
   PresentResult result;
   // Streamline also pauses when the window loses focus.
   result.generating = status && status->frames > 1 && status->status == 0;
   if (status)
   {
      result.frames = std::max(1u, status->frames);
      result.sdk_frames = status->frames;
      result.sdk_status = status->status;
      result.inputs_ready = static_cast<ID3D12Fence*>(status->inputs_ready);
      result.inputs_value = status->inputs_value;
   }
   // Not Reflex's own limit, which another tool (Display Commander) can replace
   provider.limiter.Wait(provider.rendered_interval_ms);
   Reflex::Sleep(provider.reflex, frame_id + 1);
   return result;
}

bool Suspend(DlssProvider& provider)
{
   return DlssG::Suspend(provider.state);
}

bool Unload(DlssProvider& provider)
{
   if (!DlssG::Unload(provider.state))
      return false;
   Reflex::Unload(provider.reflex);
   return true;
}

const Capabilities& GetCapabilities(const DlssProvider& provider)
{
   return provider.state.capabilities;
}

std::optional<Capabilities> Load(XeSSProvider& provider, ID3D12Device* device)
{
   const auto capabilities = XeSSFG::Load(provider.state, device);
   if (!capabilities || !XeLL::Load(provider.xell, device))
      return std::nullopt;
   return capabilities;
}

SwapchainResult CreateSwapchain(XeSSProvider& provider, const SwapchainRequest& request)
{
   return XeSSFG::CreateSwapchain(provider.state, request, provider.xell.context);
}

bool BeginFrame(XeSSProvider& provider, const FrameRequest& frame)
{
   // XeLL's limit counts the generated frames too
   XeLL::SetMode(provider.xell, frame.low_latency, frame.config.GetOutputIntervalUs(), frame.queue);
   XeSSFG::Configure(provider.state, frame.config);
   const bool tagged = frame.config.generate && provider.state.applied_enabled == true && XeSSFG::TagFrame(provider.state, frame.inputs, frame.frame_id);
   if (frame.config.generate && !tagged)
      XeSSFG::Configure(provider.state, {});
   XeLL::MarkPresentStart(provider.xell, frame.frame_id);
   return tagged;
}

PresentResult FinishFrame(XeSSProvider& provider, uint64_t frame_id)
{
   XeLL::MarkPresentEnd(provider.xell, frame_id);
   PresentResult result;
   result.frames = XeSSFG::GetPresentedFrames(provider.state);
   result.generating = result.frames > 1;
   return result;
}

PresentResult EndFrame(XeSSProvider& provider, uint64_t frame_id)
{
   const PresentResult result = FinishFrame(provider, frame_id);
   XeLL::Sleep(provider.xell, frame_id + 1);
   return result;
}

bool Suspend(XeSSProvider& provider)
{
   XeSSFG::Configure(provider.state, {});
   return !provider.state.has_swapchain || provider.state.applied_enabled == false;
}

bool Unload(XeSSProvider& provider)
{
   if (!XeSSFG::Unload(provider.state))
      return false;
   XeLL::Unload(provider.xell);
   return true;
}

const Capabilities& GetCapabilities(const XeSSProvider& provider)
{
   return provider.state.capabilities;
}

std::optional<Capabilities> Load(FsrProvider& provider, ID3D12Device* device)
{
   return FfxFg::Load(provider.state, device);
}

SwapchainResult CreateSwapchain(FsrProvider& provider, const SwapchainRequest& request)
{
   return FfxFg::CreateSwapchain(provider.state, request);
}

bool BeginFrame(FsrProvider& provider, const FrameRequest& frame)
{
   const bool generate = FfxFg::TagFrame(provider.state, frame.config, frame.inputs, frame.frame_id);
   provider.rendered_interval_ms = generate ? frame.config.GetRenderedIntervalMs() : 0.0;
   return generate;
}

PresentResult EndFrame(FsrProvider& provider, uint64_t)
{
   PresentResult result;
   result.frames = FfxFg::GetPresentedFrames(provider.state);
   result.generating = result.frames > 1;
   provider.limiter.Wait(provider.rendered_interval_ms);
   return result;
}

bool Suspend(FsrProvider& provider)
{
   return FfxFg::Suspend(provider.state);
}

bool Unload(FsrProvider& provider)
{
   return FfxFg::Unload(provider.state);
}

const Capabilities& GetCapabilities(const FsrProvider& provider)
{
   return provider.state.capabilities;
}

#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE
std::optional<Capabilities> Load(BridgeProvider& provider, ID3D12Device* device)
{
   return BridgeFG::Load(provider.state, device);
}

SwapchainResult CreateSwapchain(BridgeProvider& provider, const SwapchainRequest& request)
{
   return BridgeFG::CreateSwapchain(provider.state, request);
}

bool BeginFrame(BridgeProvider& provider, const FrameRequest& frame)
{
   const bool generate = BridgeFG::TagFrame(provider.state, frame.config, frame.inputs);
   provider.rendered_interval_ms = generate ? frame.config.GetRenderedIntervalMs() : 0.0;
   return generate;
}

PresentResult EndFrame(BridgeProvider& provider, uint64_t)
{
   PresentResult result;
   result.frames = BridgeFG::GetPresentedFrames(provider.state);
   result.generating = result.frames > 1;
   provider.limiter.Wait(provider.rendered_interval_ms);
   return result;
}

bool Suspend(BridgeProvider& provider)
{
   return BridgeFG::Suspend(provider.state);
}

bool Unload(BridgeProvider& provider)
{
   BridgeFG::Suspend(provider.state);
   provider.state = {};
   return true;
}

const Capabilities& GetCapabilities(const BridgeProvider& provider)
{
   return provider.state.capabilities;
}
#endif
} // namespace Providers
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
