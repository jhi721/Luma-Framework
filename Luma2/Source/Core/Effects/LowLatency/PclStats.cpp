#include "Effects/LowLatency/PclStats.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <shared_mutex>
#include <thread>
#include <utility>

#include <evntrace.h>
#include <TraceLoggingProvider.h>

#pragma comment(lib, "Advapi32.lib") // ETW

namespace Luma {
namespace Effects {
namespace LowLatency {
namespace PclStats {
namespace {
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

} // namespace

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

void Mark(ReflexMarker marker, uint64_t frame_id)
{
   // The other markers' values are ReflexMarker's
   constexpr uint32_t PC_LATENCY_PING = 8;
   const uint32_t value = marker == ReflexMarker::LatencyPing ? PC_LATENCY_PING : uint32_t(marker);
   // Dropped while the provider isn't registered
   TraceLoggingWrite(provider, "PCLStatsEvent", TraceLoggingUInt32(value, "Marker"), TraceLoggingUInt64(frame_id, "FrameID"));
}

bool TakePing()
{
   return ping_pending.exchange(false);
}
} // namespace PclStats
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
