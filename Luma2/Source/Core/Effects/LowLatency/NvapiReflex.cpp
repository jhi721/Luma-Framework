#include "Effects/LowLatency/NvapiReflex.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <thread>
#include <utility>

#if LUMA_USE_NVAPI
#include <evntrace.h>
#include <TraceLoggingProvider.h>
// Before nvapi.h, which leaves out the functions of the APIs not included yet
#include <d3d11.h>
#include <d3d12.h>
#include <nvapi.h>

#include "Hooks/HookManager.hpp"

#pragma comment(lib, "Advapi32.lib") // ETW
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

// PC Latency stats ("PCLStats"): Luma's markers again as ETW events, plus a ping message posted to the game's window that the frame
// handling it marks. FrameView and the NVIDIA App overlay need both to measure the PC latency, the driver doesn't pass the NVAPI markers
// on. Provider, event and field names and the ping as in NVIDIA's pclstats.h (Reflex SDK, Streamline). Only while Luma owns Reflex: a
// game or tool with its own Reflex has its own PCLStats, two would mix their events.
namespace PclStats {
TRACELOGGING_DEFINE_PROVIDER(provider, "PCLStatsTraceLoggingProvider", (0x0d216f06, 0x82a6, 0x4d49, 0xbc, 0x4f, 0x8f, 0x38, 0xae, 0x56, 0xef, 0xab));

std::atomic<bool> ping_pending = false; // Taken from the game's message queue, marked on the frame's present
std::atomic<UINT> ping_message = 0;

// Whether an ETW session enabled the provider, which wakes the ping thread
struct Listener
{
   std::shared_mutex mutex;
   bool enabled = false;
   std::condition_variable_any changed;
};

// Shared by the devices whose frames Luma marks, stopped with the last one
struct Session
{
   std::mutex mutex;
   uint32_t users = 0;
   HHOOK message_hook = nullptr;
   std::jthread ping_thread;
};

// Never destroyed: at process exit their thread is gone, possibly with a lock held
Listener& GetListener()
{
   static auto* const LISTENER = new Listener();
   return *LISTENER;
}

Session& GetSession()
{
   static auto* const SESSION = new Session();
   return *SESSION;
}

void NTAPI OnProviderControl(LPCGUID, ULONG control_code, UCHAR, ULONGLONG, ULONGLONG, PEVENT_FILTER_DESCRIPTOR, PVOID)
{
   switch (control_code)
   {
   case EVENT_CONTROL_CODE_ENABLE_PROVIDER:
   case EVENT_CONTROL_CODE_DISABLE_PROVIDER:
   {
      Listener& listener = GetListener();
      {
         std::unique_lock lock(listener.mutex);
         listener.enabled = control_code == EVENT_CONTROL_CODE_ENABLE_PROVIDER;
      }
      listener.changed.notify_all();
      break;
   }
   // No PCLSTATS_NO_PRESENT_MARKERS: Luma sets the present markers
   case EVENT_CONTROL_CODE_CAPTURE_STATE: TraceLoggingWrite(provider, "PCLStatsFlags", TraceLoggingUInt32(0u, "Flags")); break;
   default: break;
   }
}

// On the window's thread, for the messages its loop takes from the queue
LRESULT CALLBACK OnGetMessage(int code, WPARAM wparam, LPARAM lparam)
{
   if (code == HC_ACTION && wparam == PM_REMOVE && reinterpret_cast<const MSG*>(lparam)->message == ping_message)
      ping_pending = true;
   return CallNextHookEx(nullptr, code, wparam, lparam);
}

// Every 100 to 300 ms (random, as NVIDIA's) while listened to and the game is in the foreground, asleep otherwise
void PingLoop(std::stop_token stop, HWND window)
{
   Listener& listener = GetListener();
   std::minstd_rand random(GetCurrentThreadId());
   std::unique_lock lock(listener.mutex);
   while (!stop.stop_requested())
   {
      // Asleep until a session listens (it also returns on a stop, which ends the loop)
      if (!listener.changed.wait(lock, stop, [&] { return listener.enabled; }))
         continue;
      // Then a random wait, cut short by a stop or the session ending
      if (listener.changed.wait_for(lock, stop, std::chrono::milliseconds(100 + random() % 200), [&] { return !listener.enabled; }) ||
         stop.stop_requested())
         continue;
      DWORD foreground_process = 0;
      if (!GetWindowThreadProcessId(GetForegroundWindow(), &foreground_process) || foreground_process != GetCurrentProcessId())
         continue;
      TraceLoggingWrite(provider, "PCLStatsInput", TraceLoggingUInt32(ping_message, "MsgId"));
      PostMessageW(window, ping_message, 0, 0);
   }
}

void Start(HWND window)
{
   Session& session = GetSession();
   std::scoped_lock lock(session.mutex);
   if (session.users++ != 0)
      return;
   if (!ping_message)
      ping_message = RegisterWindowMessageW(L"PC_Latency_Stats_Ping");
   ping_pending = false;
   TraceLoggingRegisterEx(provider, OnProviderControl, nullptr);
   TraceLoggingWrite(provider, "PCLStatsInit");
   session.message_hook = SetWindowsHookExW(WH_GETMESSAGE, OnGetMessage, nullptr, GetWindowThreadProcessId(window, nullptr));
   session.ping_thread = std::jthread(PingLoop, window);
}

void Stop()
{
   Session& session = GetSession();
   std::scoped_lock lock(session.mutex);
   if (--session.users != 0)
      return;
   session.ping_thread = {}; // Stops and joins it
   if (const HHOOK hook = std::exchange(session.message_hook, nullptr))
      UnhookWindowsHookEx(hook);
   TraceLoggingWrite(provider, "PCLStatsShutdown");
   TraceLoggingUnregister(provider);
   // Unregistering sends no disable: a later start without a session must not ping
   Listener& listener = GetListener();
   std::unique_lock listener_lock(listener.mutex);
   listener.enabled = false;
}
} // namespace PclStats

using SleepFunction = NvAPI_Status(__cdecl*)(IUnknown*);
SleepFunction original_sleep = nullptr;
std::atomic<uint32_t> other_sleeps = 0;
thread_local uint32_t own_sleeps = 0;

NvAPI_Status __cdecl DetourSleep(IUnknown* device)
{
   if (own_sleeps == 0)
      other_sleeps++;
   return original_sleep(device);
}
} // namespace

SleepWatch::OwnSleep::OwnSleep()
{
   own_sleeps++;
}

SleepWatch::OwnSleep::~OwnSleep()
{
   own_sleeps--;
}

bool SleepWatch::Install()
{
   static std::mutex mutex;
   std::scoped_lock lock(mutex);
   if (original_sleep)
      return true;
   constexpr NvU32 SLEEP_INTERFACE_ID = 0x852CD1D2; // NvAPI_D3D_Sleep in nvapi_interface.h
   using QueryInterfaceFunction = void*(__cdecl*)(NvU32);
   const HMODULE nvapi = GetModuleHandleW(sizeof(void*) == 8 ? L"nvapi64.dll" : L"nvapi.dll");
   const auto query_interface = nvapi ? reinterpret_cast<QueryInterfaceFunction>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
   void* const sleep = query_interface ? query_interface(SLEEP_INTERFACE_ID) : nullptr;
   if (!sleep)
      return false;
   // Declared once: a failed install isn't tried again
   static const bool INSTALLED = [sleep] {
      const std::array hooks = {
         Hooks::Hook{Hooks::AddressTarget{sleep, "NvAPI_D3D_Sleep"}, reinterpret_cast<void*>(&DetourSleep), reinterpret_cast<void**>(&original_sleep)}};
      Hooks::Declare(hooks);
      return original_sleep != nullptr;
   }();
   return INSTALLED;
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
   const NV_LATENCY_MARKER_TYPE type = GetNvapiMarker(marker);
   NV_LATENCY_MARKER_PARAMS params = {NV_LATENCY_MARKER_PARAMS_VER};
   params.frameID = frame_id;
   params.markerType = type;
   NvAPI_D3D_SetLatencyMarker(device, &params);
   // PCLStats' marker values are NVAPI's. Dropped while its provider isn't registered.
   TraceLoggingWrite(PclStats::provider, "PCLStatsEvent", TraceLoggingUInt32(uint32_t(type), "Marker"), TraceLoggingUInt64(frame_id, "FrameID"));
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

bool NvapiReflex::HasSmoothMotion()
{
   // Its present layer, loaded with the device
   return GetModuleHandleW(sizeof(void*) == 8 ? L"NvPresent64.dll" : L"NvPresent.dll") != nullptr;
}

void NvapiReflex::StartStats()
{
   PclStats::Start(window);
}

void NvapiReflex::StopStats()
{
   PclStats::Stop();
}

bool NvapiReflex::TakePing()
{
   return PclStats::ping_pending.exchange(false);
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

uint32_t SleepWatch::GetOtherSleeps() { return 0; }

void NvapiReflex::SetTarget(IUnknown*, HWND) {}

std::optional<ReflexSleepStatus> NvapiReflex::GetSleepStatus() { return std::nullopt; }

bool NvapiReflex::SetMode(Mode) { return false; }

void NvapiReflex::Sleep() {}

void NvapiReflex::Mark(ReflexMarker, uint64_t) {}

std::vector<ReflexFrameReport> NvapiReflex::GetReports() { return {}; }

bool NvapiReflex::HasSmoothMotion() { return false; }

void NvapiReflex::StartStats() {}

void NvapiReflex::StopStats() {}

bool NvapiReflex::TakePing() { return false; }

void NvapiReflex::ResetFrameGenerationMultiplier() {}
#endif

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
