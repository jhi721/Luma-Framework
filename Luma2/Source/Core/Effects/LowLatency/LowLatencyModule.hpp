#pragma once

#include <optional>
#include <string_view>
#include <variant>

#include <dxgi.h>

#include "Common/Device.hpp"
#include "Effects/LowLatency/LowLatency.hpp"

struct ID3D12CommandQueue;

namespace Luma {
namespace Effects {
namespace LowLatency {
// Who lowers the latency of the presents, for the UI and luma_status
enum class Activity : uint8_t
{
   Off,
   Detecting, // The first presents, watched for the game's own Reflex
   Reflex,
   Pacer, // Luma's, where Reflex doesn't work
   FrameGeneration, // Its provider's Reflex or XeLL
   Overridden, // Another tool replaced Luma's Reflex mode with its own
   Other, // The game's or a tool's Reflex
   NativeFrameGeneration, // The game's, with its own
   SmoothMotion,
   Unsupported,
   Count,
};

std::string_view GetActivityName(Activity activity);

struct RuntimeInfo
{
   Activity activity = Activity::Detecting;
   // Averages of the last frames, 0 when unknown (Reflex's only in Development)
   double latency_ms = 0.0; // The frame's start, after the sleep, to the GPU's end of it
   double sleep_ms = 0.0; // Before a game's frame (StartGameFrame) and with frame generation's own Reflex, with the frame rate limit's wait
   bool waits_at_game_start = false; // In StartGameFrame, not after the present
};

void SetOptions(const Options& options);
void Register();
bool IsNeeded();
Mode GetMode();
RuntimeInfo GetRuntimeInfo();

void CreateDeviceObjects(ID3D11Device* device);
void ReleaseDeviceObjects(Device device);
void OnSwapchainDestroyed(const IDXGISwapChain* swapchain);

// Around the game's present, on the outside of all of Luma's work and frame generation's. Only for a device's first swapchain, so there's
// one sleep per frame. Vulkan's are in Vulkan/VulkanLowLatency.hpp.
void BeginPresent(IDXGISwapChain* swapchain, const std::variant<ID3D11Device*, ID3D12CommandQueue*>& queue, Device device);
void FinishPresent(IDXGISwapChain* swapchain, Device device);
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
