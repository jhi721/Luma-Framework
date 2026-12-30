#pragma once

#include <concepts>
#include <variant>

#include "Effects/FrameGeneration/D3D12/D3D12BridgeFG.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12DlssG.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FfxFg.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12XeLL.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12XeSSFG.hpp"
#include "Effects/LowLatency/FramePacer.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace D3D12 {
namespace Providers {
struct FrameRequest
{
   Config config;
   const FrameInputs& inputs;
   ID3D12CommandQueue* queue; // The swapchain's
   uint64_t frame_id;
   LowLatencyMode low_latency;
   const char* idle_reason = nullptr;
};

struct PresentResult
{
   uint32_t frames = 1;
   // Providers without confirmation leave the coordinator's generation status unchanged.
   bool generating = true;
   std::optional<uint32_t> sdk_frames;
   std::optional<uint32_t> sdk_status;
   ID3D12Fence* inputs_ready = nullptr;
   uint64_t inputs_value = 0;
};

using SwapchainResult = std::expected<Microsoft::WRL::ComPtr<IDXGISwapChain1>, HRESULT>;

struct NoProvider
{
   static constexpr std::optional<LowLatencyType> low_latency = std::nullopt;
   Capabilities capabilities;
};

// A provider owns its required latency integration; independent combinations cannot be constructed.
struct DlssProvider
{
   static constexpr std::optional<LowLatencyType> low_latency = LowLatencyType::Reflex;
   DlssG::State state;
   Reflex::State reflex;
   LowLatency::FrameLimiter limiter;
   double rendered_interval_ms = 0.0; // The limiter's, from BeginFrame to EndFrame
};

struct XeSSProvider
{
   static constexpr std::optional<LowLatencyType> low_latency = LowLatencyType::XeLL;
   XeSSFG::State state;
   XeLL::State xell;
};

struct FsrProvider
{
   static constexpr std::optional<LowLatencyType> low_latency = std::nullopt;
   FfxFg::State state;
   LowLatency::FrameLimiter limiter; // FSR has none
   double rendered_interval_ms = 0.0; // The limiter's, from BeginFrame to EndFrame
};

#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE
// FSR and DLSS in a 32-bit game. Neither sees the game's device, so the latency stays Effects::LowLatency's.
struct BridgeProvider
{
   static constexpr std::optional<LowLatencyType> low_latency = std::nullopt;
   BridgeFG::State state;
   LowLatency::FrameLimiter limiter;
   double rendered_interval_ms = 0.0; // The limiter's, from BeginFrame to EndFrame
};

using Backend = std::variant<NoProvider, BridgeProvider>;
#else
// Only the selected provider is constructed and loaded. A provider switch unloads the old session first.
using Backend = std::variant<NoProvider, XeSSProvider, DlssProvider, FsrProvider>;
#endif

// ---- Provider operations ----
std::optional<Capabilities> Load(NoProvider& provider, ID3D12Device* device);
SwapchainResult CreateSwapchain(NoProvider& provider, const SwapchainRequest& request);
bool BeginFrame(NoProvider& provider, const FrameRequest& frame);
PresentResult EndFrame(NoProvider& provider, uint64_t frame_id);
bool Suspend(NoProvider& provider);
bool Unload(NoProvider& provider);
const Capabilities& GetCapabilities(const NoProvider& provider);

std::optional<Capabilities> Load(DlssProvider& provider, ID3D12Device* device);
SwapchainResult CreateSwapchain(DlssProvider& provider, const SwapchainRequest& request);
bool BeginFrame(DlssProvider& provider, const FrameRequest& frame);
PresentResult EndFrame(DlssProvider& provider, uint64_t frame_id);
bool Suspend(DlssProvider& provider);
bool Unload(DlssProvider& provider);
const Capabilities& GetCapabilities(const DlssProvider& provider);

std::optional<Capabilities> Load(XeSSProvider& provider, ID3D12Device* device);
SwapchainResult CreateSwapchain(XeSSProvider& provider, const SwapchainRequest& request);
bool BeginFrame(XeSSProvider& provider, const FrameRequest& frame);
PresentResult EndFrame(XeSSProvider& provider, uint64_t frame_id);
// EndFrame without the sleep before the next frame
PresentResult FinishFrame(XeSSProvider& provider, uint64_t frame_id);
bool Suspend(XeSSProvider& provider);
bool Unload(XeSSProvider& provider);
const Capabilities& GetCapabilities(const XeSSProvider& provider);

std::optional<Capabilities> Load(FsrProvider& provider, ID3D12Device* device);
SwapchainResult CreateSwapchain(FsrProvider& provider, const SwapchainRequest& request);
bool BeginFrame(FsrProvider& provider, const FrameRequest& frame);
PresentResult EndFrame(FsrProvider& provider, uint64_t frame_id);
bool Suspend(FsrProvider& provider);
bool Unload(FsrProvider& provider);
const Capabilities& GetCapabilities(const FsrProvider& provider);

#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE
std::optional<Capabilities> Load(BridgeProvider& provider, ID3D12Device* device);
SwapchainResult CreateSwapchain(BridgeProvider& provider, const SwapchainRequest& request);
bool BeginFrame(BridgeProvider& provider, const FrameRequest& frame);
PresentResult EndFrame(BridgeProvider& provider, uint64_t frame_id);
bool Suspend(BridgeProvider& provider);
bool Unload(BridgeProvider& provider);
const Capabilities& GetCapabilities(const BridgeProvider& provider);
#endif

template <typename Provider>
concept FgProvider = requires(Provider& provider, const Provider& constant, ID3D12Device* device,
   const SwapchainRequest& request, const FrameRequest& frame, uint64_t frame_id) {
   { Provider::low_latency } -> std::convertible_to<std::optional<LowLatencyType>>;
   { Load(provider, device) } -> std::same_as<std::optional<Capabilities>>;
   { CreateSwapchain(provider, request) } -> std::same_as<SwapchainResult>;
   { BeginFrame(provider, frame) } -> std::same_as<bool>;
   { EndFrame(provider, frame_id) } -> std::same_as<PresentResult>;
   { Suspend(provider) } -> std::same_as<bool>;
   { Unload(provider) } -> std::same_as<bool>;
   { GetCapabilities(constant) } -> std::same_as<const Capabilities&>;
};

static_assert(FgProvider<NoProvider> && FgProvider<DlssProvider> && FgProvider<XeSSProvider> && FgProvider<FsrProvider>);
#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE
static_assert(FgProvider<BridgeProvider>);
#endif
} // namespace Providers
} // namespace D3D12
} // namespace FG
} // namespace Effects
} // namespace Luma
