#include "Effects/LowLatency/LowLatencyModule.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include <dxgi1_4.h>

#include "Common/DeviceTable.hpp"
#include "Compatibility/CompatibilityModule.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/LowLatency/LowLatencyKeys.hpp"
#include "Effects/LowLatency/LowLatencyPolicy.hpp"
#include "Effects/LowLatency/NvapiReflex.hpp"
#include "Effects/LowLatency/PresentPacer.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Trace/Trace.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Effects {
namespace LowLatency {
namespace {
#if DEVELOPMENT
constexpr bool MARKS_WHEN_OFF = true;
#else
constexpr bool MARKS_WHEN_OFF = false;
#endif

constexpr std::array<std::string_view, size_t(Mode::Count)> MODE_LABELS = {"Off", "On", "On + Boost"};

struct DeviceState
{
   const IDXGISwapChain* swapchain = nullptr; // Only compared
   uint32_t vendor_id = 0;
   NvapiReflex reflex;
   ReflexSession session{reflex, MARKS_WHEN_OFF};
   PresentPacer pacer;
   Plan plan;
   bool dlss_g_owned = false;
   uint64_t presents = 0;
   Activity logged_activity = Activity::Detecting;
   double reflex_sleep_ms = 0.0;
};

Options options;
std::atomic<Activity> current_activity = Activity::Detecting;
std::atomic<double> current_latency_ms = 0.0;
std::atomic<double> current_sleep_ms = 0.0;

// Never destroyed: at process exit the threads of its states are gone
DeviceTable<DeviceState>& GetStates()
{
   static auto* const STATES = new DeviceTable<DeviceState>();
   return *STATES;
}

DeviceState* FindState(Device device)
{
   return GetStates().Find(Hooks::DeviceProxy::GetDeviceKey(device));
}

bool IsPacerForced()
{
#if DEVELOPMENT
   return Settings::Get(Keys::FORCE_PACER);
#else
   return false;
#endif
}

// The device as the driver knows it
IUnknown* GetNativeDevice(Device device)
{
   return std::visit(
      Overloaded{
         [](ID3D11Device* d3d11) { return Hooks::DeviceProxy::Unwrap(d3d11); },
         [](ID3D12Device* d3d12) { return Hooks::DeviceProxy::Unwrap(d3d12); },
         [](auto) -> IUnknown* { return nullptr; },
      },
      device);
}

PresentConditions GetConditions(IDXGISwapChain* swapchain, const DeviceState& state)
{
   namespace Proxy = Display::D3D11::D3D12SwapchainProxy;
   IDXGISwapChain* const visible = Proxy::GetFrameGenerationSwapchain(swapchain);
   return {
      .fg_owns_latency = FG::D3D12::OwnsLatency(swapchain),
      .native_fg = Compatibility::HasNativeFg(),
      .via_d3d12_proxy = Proxy::IsProxied(swapchain),
      .xell_on_nvidia = visible && state.vendor_id == FG::VENDOR_NVIDIA && FG::D3D12::GetSwapchainType(visible) == FG::Type::XeSSFG &&
         FG::GetRuntimeInfo().generating,
      .force_pacer = IsPacerForced(),
   };
}

Activity GetActivity(const DeviceState& state, const PresentConditions& conditions, Mode mode)
{
   if (conditions.fg_owns_latency)
      return Activity::FrameGeneration;
   if (conditions.native_fg)
      return Activity::NativeFrameGeneration;
   const ReflexState reflex = state.session.GetState();
   if (!conditions.via_d3d12_proxy && reflex == ReflexState::Other)
      return Activity::Other;
   if (!conditions.via_d3d12_proxy && reflex == ReflexState::SmoothMotion)
      return Activity::SmoothMotion;
   if (state.pacer.IsUnsupported())
      return Activity::Unsupported;
   if (mode == Mode::Off)
      return Activity::Off;
   if (state.plan.paces)
      return Activity::Pacer;
   if (conditions.via_d3d12_proxy)
      return Activity::FrameGeneration; // XeLL
   if (reflex == ReflexState::Running)
      return state.session.IsOverridden() ? Activity::Overridden : Activity::Reflex;
   return Activity::Detecting;
}

void PublishInfo(DeviceState& state, const PresentConditions& conditions, Mode mode)
{
   const Activity activity = GetActivity(state, conditions, mode);
   if (std::exchange(state.logged_activity, activity) != activity)
   {
      const char* const reason = activity == Activity::Other ? state.session.GetOtherReason() : nullptr;
      Log::Info("LowLatency: {}{}{}", GetActivityName(activity), reason ? ", " : "", reason ? reason : "");
   }
   current_activity = activity;
   if (state.plan.paces)
   {
      current_latency_ms = state.pacer.GetLatencyMs();
      current_sleep_ms = state.pacer.GetSleepMs();
      return;
   }
   current_sleep_ms = state.plan.runs_reflex ? state.reflex_sleep_ms : 0.0;
#if DEVELOPMENT
   // The driver's reports, also with Reflex off (Luma then sets markers without the sleep), to compare
   constexpr uint64_t REPORT_INTERVAL = 30;
   if (state.presents % REPORT_INTERVAL != 0 || state.session.GetState() == ReflexState::Unsupported)
      return;
   double latency_ms = 0.0;
   uint32_t frames = 0;
   for (const ReflexFrameReport& report : state.reflex.GetReports())
   {
      latency_ms += report.latency_ms;
      frames += report.latency_ms > 0.0 ? 1 : 0;
   }
   current_latency_ms = frames ? latency_ms / frames : 0.0;
#else
   current_latency_ms = 0.0;
#endif
}

// Before the present: picks who lowers its latency
void StartFrame(DeviceState& state, const PresentConditions& conditions)
{
   const Plan plan = GetPlan(conditions, state.session.GetState(), GetMode());
   const bool reflex_was_running = std::exchange(state.plan, plan).runs_reflex;
   if (plan.runs_reflex != reflex_was_running && state.presents != 0)
   {
      if (!plan.runs_reflex)
         state.session.Pause();
      else
      {
         if (state.dlss_g_owned)
            state.reflex.ResetFrameGenerationMultiplier();
         state.session.Restart();
      }
   }
   state.presents++;
   if (plan.runs_reflex)
      state.session.BeginPresent();
}

// After it: sleeps
void FinishFrame(DeviceState& state, const PresentConditions& conditions)
{
   const Mode mode = GetMode();
   if (state.plan.runs_reflex)
   {
      const double presented_ms = GetTimeMs();
      state.session.FinishPresent(IsPacerForced() ? Mode::Off : mode);
      state.reflex_sleep_ms = std::lerp(state.reflex_sleep_ms, GetTimeMs() - presented_ms, 0.05);
   }
   state.pacer.FinishPresent();
   PublishInfo(state, conditions, mode);
}

std::optional<std::string> GetDisabledReason()
{
   switch (current_activity)
   {
   case Activity::Other: return "The game or another tool (e.g. Display Commander) already runs NVIDIA Reflex, Luma leaves it to them";
   case Activity::NativeFrameGeneration: return "The game's frame generation is running, with its own latency reduction";
   case Activity::SmoothMotion:
      return "Off while NVIDIA Smooth Motion is on for this game: it already turns on the driver's low latency mode itself,\nand NVIDIA "
             "Reflex on top of it gains nothing";
   case Activity::Unsupported: return "Requires an NVIDIA GPU, or a newer version of Windows";
   default: return std::nullopt;
   }
}

const std::array SETTINGS = {
   Settings::Setting{
      .key = Keys::MODE.key,
      .label = "Low Latency",
      .tooltip = "Reduces system latency and increases PC responsiveness.\n"
                 "NVIDIA Reflex on NVIDIA GPUs, where \"On + Boost\" can slightly increase GPU power draw. Luma does it itself on the others, and "
                 "in DX11 games with Frame Generation: \"On + Boost\" is the same as \"On\" there.\n"
                 "DLSS and XeSS Frame Generation come with their own (Reflex and Intel XeLL), which stays on while generating.\n"
                 "Turn it off if the game or another tool already does the same (e.g. AMD Anti-Lag 2). If another tool replaces Luma's Reflex "
                 "mode (e.g. Display Commander), set its Reflex mode to \"Game Defaults\" to use Luma's.",
      .section = Settings::Section::Latency,
      .default_value = int32_t(Mode::On),
      .enum_labels = MODE_LABELS,
      .is_visible = []() { return IsNeeded() || FG::IsNeeded(); },
      .disabled_reason = &GetDisabledReason,
   },
   Settings::Setting{
      .key = Keys::FORCE_PACER.key,
      .label = "Force Luma's Frame Pacer",
      .tooltip = "Runs what other GPUs get in place of Reflex, on an NVIDIA GPU.",
      .section = Settings::Section::Latency,
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .is_visible = &IsNeeded,
   },
};
} // namespace

std::string_view GetActivityName(Activity activity)
{
   switch (activity)
   {
   case Activity::Off: return "Off";
   case Activity::Detecting: return "Detecting";
   case Activity::Reflex: return "Reflex";
   case Activity::Pacer: return "Luma's frame pacer";
   case Activity::FrameGeneration: return "Frame generation's own";
   case Activity::Overridden: return "Reflex, its mode replaced by another tool";
   case Activity::Other: return "Reflex of the game or another tool";
   case Activity::NativeFrameGeneration: return "The game's frame generation";
   case Activity::SmoothMotion: return "NVIDIA Smooth Motion";
   case Activity::Unsupported: return "Unsupported";
   case Activity::Count: break;
   }
   return "None";
}

void SetOptions(const Options& value)
{
   options = value;
}

void Register()
{
   Settings::Register(SETTINGS, Settings::Kind::Luma);
#if DEVELOPMENT
   Trace::RegisterValue("LowLatency.Activity", []() { return double(size_t(current_activity.load())); });
   Trace::RegisterValue("LowLatency.LatencyMs", []() { return current_latency_ms.load(); });
   Trace::RegisterValue("LowLatency.SleepMs", []() { return current_sleep_ms.load(); });
#endif
}

bool IsNeeded()
{
   return options.enable && Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12});
}

Mode GetMode()
{
   const uint32_t value = Settings::Get(Keys::MODE);
   return value < uint32_t(Mode::Count) ? Mode(value) : Mode::Off;
}

RuntimeInfo GetRuntimeInfo()
{
   return {.activity = current_activity, .latency_ms = current_latency_ms, .sleep_ms = current_sleep_ms};
}

void CreateDeviceObjects(ID3D11Device* device)
{
   if (!IsNeeded())
      return;
   Hooks::Scope::Guard scope;
   ComPtr<IDXGIDevice1> dxgi_device;
   ComPtr<IDXGIAdapter> adapter;
   DXGI_ADAPTER_DESC desc = {};
   if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))))
      return;
   // Many games leave it at 3, which adds a lot of input latency. Without effect on a swapchain with the waitable object, whose game
   // limits the queue itself. A game that sets its own later wins.
   dxgi_device->SetMaximumFrameLatency(1);
   DeviceState* state = GetStates().FindOrCreate(Hooks::DeviceProxy::GetDeviceKey(device));
   if (state && SUCCEEDED(dxgi_device->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)))
      state->vendor_id = desc.VendorId;
}

void ReleaseDeviceObjects(Device device)
{
   Hooks::Scope::Guard scope;
   GetStates().Erase(Hooks::DeviceProxy::GetDeviceKey(device));
}

void OnSwapchainDestroyed(const IDXGISwapChain* swapchain)
{
   DeviceTable<DeviceState>& states = GetStates();
   std::unique_lock lock(states.mutex);
   for (const auto& entry : states.entries)
      if (entry.value->swapchain == swapchain)
         entry.value->swapchain = nullptr;
}

void BeginPresent(IDXGISwapChain* swapchain, const std::variant<ID3D11Device*, ID3D12CommandQueue*>& queue, Device device)
{
   if (!IsNeeded())
      return;
   DeviceState* const state = GetStates().FindOrCreate(Hooks::DeviceProxy::GetDeviceKey(device));
   if (!state || (state->swapchain && state->swapchain != swapchain))
      return;
   if (!state->swapchain)
   {
      state->swapchain = swapchain;
      DXGI_SWAP_CHAIN_DESC desc = {};
      swapchain->GetDesc(&desc);
      state->reflex.SetTarget(GetNativeDevice(device), desc.OutputWindow);
   }
   StartFrame(*state, GetConditions(swapchain, *state));
   state->dlss_g_owned = FG::D3D12::GetSwapchainType(swapchain) == FG::Type::DlssG;
   if (state->plan.paces)
      state->pacer.BeginPresent(queue);
}

void FinishPresent(IDXGISwapChain* swapchain, Device device)
{
   DeviceState* const state = IsNeeded() ? FindState(device) : nullptr;
   if (state && state->swapchain == swapchain && state->presents != 0)
      FinishFrame(*state, GetConditions(swapchain, *state));
}

} // namespace LowLatency
} // namespace Effects
} // namespace Luma
