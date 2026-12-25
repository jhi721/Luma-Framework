#pragma once

#include <Windows.h>

#include "Effects/LowLatency/PclStats.hpp"
#include "Effects/LowLatency/ReflexSession.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
// Every NvAPI_D3D_Sleep of the process: the game's or a tool's Reflex, found on its first call. Hooked on the driver's function, the
// address nvapi_QueryInterface gives every caller, NVIDIA Streamline included. A tool that sleeps through its own hook's trampoline
// (Display Commander, only while nobody else sleeps) bypasses it.
namespace SleepWatch {
// Around a sleep of Luma's own, on its thread
struct OwnSleep
{
   OwnSleep();
   ~OwnSleep();
   OwnSleep(const OwnSleep&) = delete;
   OwnSleep& operator=(const OwnSleep&) = delete;
};

// False without the driver's NVAPI
bool Install();
// The same for NvAPI_Vulkan_Sleep, which NVIDIA's older Vulkan Reflex library (NvLowLatencyVk.dll) calls
bool InstallVulkan();
// Counts up for as long as the process lives: compare it with an earlier count
uint32_t GetOtherSleeps();
} // namespace SleepWatch

// NVIDIA Smooth Motion's present layer, loaded with the device
bool IsSmoothMotionLoaded();

// What neither of NVIDIA's APIs, NVAPI and VK_NV_low_latency2, does
class DriverReflex : public ReflexBackend
{
public:
   bool HasSmoothMotion() override { return IsSmoothMotionLoaded(); }

   void StartStats() override { PclStats::Start(window); }

   void StopStats() override { PclStats::Stop(); }

   bool TakePing() override { return PclStats::TakePing(); }

protected:
   HWND window = nullptr; // The game's, for the latency ping
};

// Null calls all fail (no NVAPI in this build, or no NVIDIA driver): the session is Unsupported then
class NvapiReflex final : public DriverReflex
{
public:
   // At every present: the game's D3D11 or D3D12 device, not a proxy, and its window
   void SetTarget(IUnknown* new_device, HWND new_window);

   std::optional<ReflexSleepStatus> GetSleepStatus() override;
   bool SetMode(Mode mode) override;
   void Sleep() override;
   void Mark(ReflexMarker marker, uint64_t frame_id) override;
   std::vector<ReflexFrameReport> GetReports() override;
   bool WatchOtherSleeps() override;
   uint32_t GetOtherSleeps() override;

   // After DLSS-G went: the driver would keep the multiplier Streamline gave it, and stretch every later limit by it. Not while
   // Streamline generates, which only sets it when it changes.
   void ResetFrameGenerationMultiplier();

private:
   IUnknown* device = nullptr;
};
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
