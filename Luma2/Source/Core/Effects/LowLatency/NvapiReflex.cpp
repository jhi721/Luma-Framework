#include "Effects/LowLatency/NvapiReflex.hpp"

#include <array>
#include <atomic>
#include <mutex>

#if LUMA_USE_NVAPI
// Before nvapi.h, which leaves out the functions of the APIs not included yet
#include <d3d11.h>
#include <d3d12.h>
#include <nvapi.h>

#include "Hooks/HookManager.hpp"
#endif

namespace Luma {
namespace Effects {
namespace LowLatency {
#if LUMA_USE_NVAPI
namespace {
bool IsNvapiLoaded()
{
   static const bool LOADED = NvAPI_Initialize() == NVAPI_OK;
   return LOADED;
}

NV_LATENCY_MARKER_TYPE GetNvapiMarker(ReflexMarker marker)
{
   switch (marker)
   {
   case ReflexMarker::SimulationStart: return SIMULATION_START;
   case ReflexMarker::SimulationEnd: return SIMULATION_END;
   case ReflexMarker::RenderSubmitStart: return RENDERSUBMIT_START;
   case ReflexMarker::RenderSubmitEnd: return RENDERSUBMIT_END;
   case ReflexMarker::PresentStart: return PRESENT_START;
   case ReflexMarker::PresentEnd: return PRESENT_END;
   case ReflexMarker::LatencyPing: return PC_LATENCY_PING;
   }
   return SIMULATION_START;
}

std::atomic<uint32_t> other_sleeps = 0;
thread_local uint32_t own_sleeps = 0;

// NvAPI_D3D_Sleep(IUnknown*) and NvAPI_Vulkan_Sleep(HANDLE, NvU64)
template <typename... Args>
struct SleepHook
{
   static inline NvAPI_Status(__cdecl* original)(Args...) = nullptr;

   static NvAPI_Status __cdecl Detour(Args... args)
   {
      if (own_sleeps == 0)
         other_sleeps++;
      return original(args...);
   }

   // Declared once: a failed install isn't tried again
   static bool Install(NvU32 interface_id, const char* name)
   {
      static std::mutex mutex;
      static bool declared = false;
      std::scoped_lock lock(mutex);
      using QueryInterfaceFunction = void*(__cdecl*)(NvU32);
      const HMODULE nvapi = GetModuleHandleW(sizeof(void*) == 8 ? L"nvapi64.dll" : L"nvapi.dll");
      const auto query_interface = nvapi ? reinterpret_cast<QueryInterfaceFunction>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
      void* const sleep = !declared && query_interface ? query_interface(interface_id) : nullptr;
      if (sleep)
      {
         declared = true;
         const std::array hooks = {
            Hooks::Hook{Hooks::AddressTarget{sleep, name}, reinterpret_cast<void*>(&Detour), reinterpret_cast<void**>(&original)}};
         Hooks::Declare(hooks);
      }
      return original != nullptr;
   }
};
} // namespace

SleepWatch::OwnSleep::OwnSleep()
{
   own_sleeps++;
}

SleepWatch::OwnSleep::~OwnSleep()
{
   own_sleeps--;
}

// Their IDs are nvapi_interface.h's
bool SleepWatch::Install()
{
   return SleepHook<IUnknown*>::Install(0x852CD1D2, "NvAPI_D3D_Sleep");
}

bool SleepWatch::InstallVulkan()
{
   return IsNvapiLoaded() && SleepHook<HANDLE, NvU64>::Install(0x36732B1E, "NvAPI_Vulkan_Sleep");
}

uint32_t SleepWatch::GetOtherSleeps()
{
   return other_sleeps;
}

void NvapiReflex::SetTarget(IUnknown* new_device, HWND new_window)
{
   device = new_device;
   window = new_window;
}

std::optional<ReflexSleepStatus> NvapiReflex::GetSleepStatus()
{
   NV_GET_SLEEP_STATUS_PARAMS status = {NV_GET_SLEEP_STATUS_PARAMS_VER};
   if (!IsNvapiLoaded() || NvAPI_D3D_GetSleepStatus(device, &status) != NVAPI_OK)
      return std::nullopt;
   return ReflexSleepStatus{.low_latency = status.bLowLatencyMode != 0, .game_sleep = status.bUseGameSleep != 0};
}

bool NvapiReflex::SetMode(Mode mode)
{
   NV_SET_SLEEP_MODE_PARAMS params = {NV_SET_SLEEP_MODE_PARAMS_VER};
   params.bLowLatencyMode = mode != Mode::Off;
   params.bLowLatencyBoost = mode == Mode::OnBoost;
   return IsNvapiLoaded() && NvAPI_D3D_SetSleepMode(device, &params) == NVAPI_OK;
}

void NvapiReflex::Sleep()
{
   const SleepWatch::OwnSleep own;
   NvAPI_D3D_Sleep(device);
}

void NvapiReflex::Mark(ReflexMarker marker, uint64_t frame_id)
{
   NV_LATENCY_MARKER_PARAMS params = {NV_LATENCY_MARKER_PARAMS_VER};
   params.frameID = frame_id;
   params.markerType = GetNvapiMarker(marker);
   NvAPI_D3D_SetLatencyMarker(device, &params);
   PclStats::Mark(marker, frame_id);
}

std::vector<ReflexFrameReport> NvapiReflex::GetReports()
{
   thread_local NV_LATENCY_RESULT_PARAMS latency; // ~15 KB
   latency = {};
   latency.version = NV_LATENCY_RESULT_PARAMS_VER;
   std::vector<ReflexFrameReport> reports;
   if (!IsNvapiLoaded() || NvAPI_D3D_GetLatency(device, &latency) != NVAPI_OK)
      return reports;
   for (const auto& frame : latency.frameReport)
   {
      if (frame.frameID == 0)
         continue;
      const bool timed = frame.simStartTime != 0 && frame.gpuRenderEndTime > frame.simStartTime;
      reports.push_back({
         .frame_id = frame.frameID,
         .latency_ms = timed ? double(frame.gpuRenderEndTime - frame.simStartTime) / 1000.0 : 0.0,
         .gpu_ms = double(frame.gpuActiveRenderTimeUs) / 1000.0,
      });
   }
   return reports;
}

void NvapiReflex::ResetFrameGenerationMultiplier()
{
   NV_SET_REFLEX_SYNC_PARAMS params = {NV_SET_REFLEX_SYNC_PARAMS_VER};
   params.fgMultiplier = 1;
   if (IsNvapiLoaded())
      NvAPI_D3D_SetReflexSync(device, &params);
}
#else
SleepWatch::OwnSleep::OwnSleep() = default;
SleepWatch::OwnSleep::~OwnSleep() = default;

bool SleepWatch::Install() { return false; }

bool SleepWatch::InstallVulkan() { return false; }

uint32_t SleepWatch::GetOtherSleeps() { return 0; }

void NvapiReflex::SetTarget(IUnknown*, HWND) {}

std::optional<ReflexSleepStatus> NvapiReflex::GetSleepStatus() { return std::nullopt; }

bool NvapiReflex::SetMode(Mode) { return false; }

void NvapiReflex::Sleep() {}

void NvapiReflex::Mark(ReflexMarker, uint64_t) {}

std::vector<ReflexFrameReport> NvapiReflex::GetReports() { return {}; }

void NvapiReflex::ResetFrameGenerationMultiplier() {}
#endif

bool IsSmoothMotionLoaded()
{
   return GetModuleHandleW(sizeof(void*) == 8 ? L"NvPresent64.dll" : L"NvPresent.dll") != nullptr;
}

bool NvapiReflex::WatchOtherSleeps()
{
   return SleepWatch::Install();
}

uint32_t NvapiReflex::GetOtherSleeps()
{
   return SleepWatch::GetOtherSleeps();
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
