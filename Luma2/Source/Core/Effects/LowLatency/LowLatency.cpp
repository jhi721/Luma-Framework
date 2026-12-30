#include "Effects/LowLatency/LowLatencyModule.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <dxgi1_4.h>

#include "Common/DeviceTable.hpp"
#include "Compatibility/CompatibilityModule.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/LowLatency/GameFrames.hpp"
#include "Effects/LowLatency/LowLatencyKeys.hpp"
#include "Effects/LowLatency/LowLatencyPolicy.hpp"
#include "Effects/LowLatency/NvapiReflex.hpp"
#include "Effects/LowLatency/PresentPacer.hpp"
#include "Effects/LowLatency/Vulkan/VulkanFrameEnds.hpp"
#include "Effects/LowLatency/Vulkan/VulkanLowLatency.hpp"
#include "Effects/LowLatency/Vulkan/VulkanReflex.hpp"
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
   explicit DeviceState(Api api = Api::D3D11) : api(api) {}

   const Api api; // D3D12 counts as D3D11: only Vulkan's Reflex is another one
   std::mutex target_mutex; // Vulkan's, of the next three: a game can present another window on another thread
   uint64_t swapchain = 0; // Its pointer or handle, only compared
   HWND window = nullptr;
   bool is_presenting = false; // Between Vulkan's BeginPresent and the end of its FinishPresent
   uint32_t vendor_id = 0;
   bool limits_queue = false; // D3D11 (LimitQueue)
   UINT game_queue = 0; // Then: what it was
   NvapiReflex nvapi_reflex;
   VulkanReflex vulkan_reflex;
   ReflexBackend& reflex = api == Api::Vulkan ? static_cast<ReflexBackend&>(vulkan_reflex) : nvapi_reflex;
   ReflexSession session{reflex, MARKS_WHEN_OFF};
   PresentPacer pacer;
   Plan plan;
   bool dlss_g_owned = false;
   uint64_t presents = 0;
   Activity logged_activity = Activity::Detecting;
   double reflex_sleep_ms = 0.0;

   // ---- For StartGameFrame, Vulkan's ----
   const Hooks::Vulkan::DeviceDispatch* dispatch = nullptr; // Lives longer than this
   std::atomic<Plan> game_plan = {};
   std::atomic<double> game_sleep_ms = 0.0;
};

Options options;
std::atomic<Activity> current_activity = Activity::Detecting;
std::atomic<double> current_latency_ms = 0.0;
std::atomic<double> current_sleep_ms = 0.0;
std::atomic<bool> waits_at_game_start = false;

// Never destroyed: at process exit the threads of its states are gone
DeviceTable<DeviceState>& GetStates()
{
   static auto* const STATES = new DeviceTable<DeviceState>();
   return *STATES;
}

uint64_t GetSwapchainKey(const IDXGISwapChain* swapchain)
{
   return reinterpret_cast<uintptr_t>(swapchain);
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

// While the setting is on, a queue of one frame: many D3D11 games leave it at 3, which adds a lot of input latency. Without effect on a swapchain with the
// waitable object, whose game limits the queue itself. A game that sets its own later wins.
void LimitQueue(DeviceState& state, ID3D11Device* device, Mode mode)
{
   const bool limits = mode != Mode::Off;
   ComPtr<IDXGIDevice1> dxgi_device;
   UINT current = 0;
   if (state.limits_queue == limits || FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) || FAILED(dxgi_device->GetMaximumFrameLatency(&current)))
      return;
   state.limits_queue = limits;
   if (limits)
   {
      state.game_queue = current;
      dxgi_device->SetMaximumFrameLatency(1);
   }
   else if (current == 1) // Else the game's own
      dxgi_device->SetMaximumFrameLatency(state.game_queue);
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
      return mode == Mode::Off ? Activity::Off : Activity::FrameGeneration;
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

// `at_game_start`: the wait after this present was left to the game's call
void PublishInfo(DeviceState& state, const PresentConditions& conditions, Mode mode, bool at_game_start)
{
   const Activity activity = GetActivity(state, conditions, mode);
   if (std::exchange(state.logged_activity, activity) != activity)
   {
      const char* const reason = activity == Activity::Other ? state.session.GetOtherReason() : nullptr;
      Log::Info("LowLatency: {}{}{}", GetActivityName(activity), reason ? ", " : "", reason ? reason : "");
   }
   current_activity = activity;
   waits_at_game_start = at_game_start;
   if (state.plan.paces)
      current_sleep_ms = state.pacer.GetSleepMs();
   else
      current_sleep_ms = state.plan.runs_reflex ? state.reflex_sleep_ms : 0.0;
   if (at_game_start)
      current_sleep_ms = state.game_sleep_ms.load();
   if (state.plan.paces)
   {
      current_latency_ms = state.pacer.GetLatencyMs();
      return;
   }
#if DEVELOPMENT
   // The driver's reports, also with Reflex off (Luma then sets markers without the sleep), to compare
   constexpr uint64_t REPORT_INTERVAL = 30;
   if (conditions.fg_owns_latency || state.presents % REPORT_INTERVAL != 0 || state.session.GetState() == ReflexState::Unsupported)
      return;
   std::vector<double> latencies_ms;
   for (const ReflexFrameReport& report : state.reflex.GetReports())
   {
      if (report.latency_ms > 0.0)
         latencies_ms.push_back(report.latency_ms);
   }
   current_latency_ms = GetMedian(latencies_ms);
#else
   current_latency_ms = 0.0;
#endif
}

// Before the present: picks who lowers its latency
void PickPlan(DeviceState& state, const PresentConditions& conditions)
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
            state.nvapi_reflex.ResetFrameGenerationMultiplier();
         state.session.Restart();
      }
   }
   state.presents++;
}

// After it: sleeps, unless the game's call does (`game_present`, none in a game without it)
void FinishFrame(DeviceState& state, const PresentConditions& conditions, const std::optional<GameFrames::Present>& game_present = std::nullopt)
{
   const Mode mode = GetMode();
   const bool waits = !game_present || game_present->waits;
   if (state.plan.runs_reflex)
   {
      const double presented_ms = GetTimeMs();
      const Mode reflex_mode = (IsPacerForced() ? Mode::Off : mode);
      if (waits)
         state.session.FinishPresent(reflex_mode);
      else
         state.session.EndFrame(reflex_mode);
      state.reflex_sleep_ms = std::lerp(state.reflex_sleep_ms, GetTimeMs() - presented_ms, 0.05);
   }
   if (game_present)
      state.pacer.EndPresent();
   if (!game_present)
      state.pacer.FinishPresent();
   else if (waits && state.plan.paces)
      state.pacer.WaitForStart(0);
   PublishInfo(state, conditions, mode, !waits);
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

// DLSS-G reports Reflex as missing and XeSS-FG an error, and neither generates then
std::optional<std::string> GetOffReason()
{
   const FG::RuntimeInfo fg = FG::GetRuntimeInfo();
   if (!fg.active_provider || !fg.active_low_latency || !FG::ShouldGenerate() || !FG::MatchesSelection(*fg.active_provider, FG::GetProvider()))
      return std::nullopt;
   return std::format("{} doesn't generate frames without {}", FG::GetTypeName(*fg.active_provider), FG::GetLowLatencyName(*fg.active_low_latency));
}

constexpr std::array RULES = {
   Settings::Compatibility::Rule{
      .id = "low-latency.off-frame-generation", .setting = Keys::MODE.key, .option = int32_t(Mode::Off), .check = &GetOffReason, .fallback = int32_t(Mode::On)},
};

const std::array SETTINGS = {
   Settings::Setting{
      .key = Keys::MODE.key,
      .label = "Low Latency",
      .tooltip = "Reduces system latency and increases PC responsiveness.\n"
                 "NVIDIA Reflex on NVIDIA GPUs, where \"On + Boost\" can slightly increase GPU power draw. Luma does it itself on the others, and "
                 "in DX11 games with Frame Generation: \"On + Boost\" is the same as \"On\" there.\n"
                 "DLSS and XeSS Frame Generation come with their own (Reflex and Intel XeLL), without which they don't generate: \"Off\" can't be "
                 "picked with them.\n"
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
   Settings::Compatibility::Register(RULES);
#if DEVELOPMENT
   Trace::RegisterValue("LowLatency.Activity", []() { return double(size_t(current_activity.load())); });
   Trace::RegisterValue("LowLatency.LatencyMs", []() { return current_latency_ms.load(); });
   Trace::RegisterValue("LowLatency.SleepMs", []() { return current_sleep_ms.load(); });
   Trace::RegisterValue("LowLatency.WaitsAtGameStart", []() { return waits_at_game_start ? 1.0 : 0.0; });
#endif
}

bool IsNeeded()
{
   return options.enable && Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12, Api::Vulkan});
}

Mode GetMode()
{
   const uint32_t value = Settings::Get(Keys::MODE);
   const Mode picked = value < uint32_t(Mode::Count) ? Mode(value) : Mode::Off;
   return picked == Mode::Off ? Mode(Settings::Compatibility::GetEffectiveOption(Keys::MODE.key, int32_t(picked))) : picked;
}

RuntimeInfo GetRuntimeInfo()
{
   return {.activity = current_activity, .latency_ms = current_latency_ms, .sleep_ms = current_sleep_ms, .waits_at_game_start = waits_at_game_start};
}

void StartGameFrame()
{
   if (!IsNeeded())
      return;
   const double called_ms = GetTimeMs();
   const std::optional<GameFrames::Start> start = GetGameFrames().BeginStart(called_ms);
   if (!start)
      return;
   DeviceState& state = *GetStates().Find(start->device); // Until EndStart
   Hooks::Scope::Guard scope;
   GameFrame frame = {.number = start->number};
   const Plan plan = state.game_plan;
   const double earliest_ms = (plan.paces ? state.pacer.GetEarliestStartMs(called_ms) : 0.0);
   // The order after a present: the limiter, frame generation's own sleep, then Luma's
   frame.fg_id = FG::Vulkan::StartGameFrame(*state.dispatch);
   if (plan.paces)
      state.pacer.WaitForStart(start->frames_ahead, earliest_ms);
   if (plan.runs_reflex)
      frame.reflex_id = state.session.StartGameFrame();
   frame.start_ms = GetTimeMs();
   state.game_sleep_ms = std::lerp(state.game_sleep_ms.load(), frame.start_ms - called_ms, 0.05);
   GetGameFrames().EndStart(frame);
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
   DeviceState* state = GetStates().FindOrCreate(Hooks::DeviceProxy::GetDeviceKey(device));
   if (state)
      LimitQueue(*state, device, GetMode());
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
      if (entry.value->api != Api::Vulkan && entry.value->swapchain == GetSwapchainKey(swapchain))
         entry.value->swapchain = 0;
}

void BeginPresent(IDXGISwapChain* swapchain, const std::variant<ID3D11Device*, ID3D12CommandQueue*>& queue, Device device)
{
   if (!IsNeeded())
      return;
   DeviceState* const state = GetStates().FindOrCreate(Hooks::DeviceProxy::GetDeviceKey(device));
   const uint64_t key = GetSwapchainKey(swapchain);
   if (!state || (state->swapchain && state->swapchain != key))
      return;
   if (!state->swapchain)
   {
      state->swapchain = key;
      DXGI_SWAP_CHAIN_DESC desc = {};
      swapchain->GetDesc(&desc);
      state->nvapi_reflex.SetTarget(GetNativeDevice(device), desc.OutputWindow);
   }
   if (ID3D11Device* const* const d3d11 = std::get_if<ID3D11Device*>(&device))
      LimitQueue(*state, *d3d11, GetMode());
   PickPlan(*state, GetConditions(swapchain, *state));
   if (state->plan.runs_reflex)
      state->session.BeginPresent();
   state->dlss_g_owned = FG::D3D12::GetSwapchainType(swapchain) == FG::Type::DlssG;
   if (state->plan.paces)
      state->pacer.BeginPresent(std::visit([](auto* presenter) { return PresentQueue(presenter); }, queue));
}

void FinishPresent(IDXGISwapChain* swapchain, Device device)
{
   DeviceState* const state = IsNeeded() ? FindState(device) : nullptr;
   if (state && state->swapchain == GetSwapchainKey(swapchain) && state->presents != 0)
      FinishFrame(*state, GetConditions(swapchain, *state));
}

namespace Vulkan {
namespace {
PresentConditions GetConditions(const Hooks::Vulkan::DeviceDispatch& dispatch, const DeviceState& state)
{
   const bool in_d3d12 = FG::Vulkan::PresentsInD3D12(dispatch);
   return {
      .fg_owns_latency = !in_d3d12 && FG::Vulkan::OwnsLatency(dispatch),
      .native_fg = Compatibility::HasNativeFg(),
      .via_d3d12_proxy = in_d3d12,
      .xell_on_nvidia = in_d3d12 && !GetGameFrames().IsUsed() && state.vendor_id == FG::VENDOR_NVIDIA && FG::GetRuntimeInfo().generating,
      .force_pacer = IsPacerForced(),
   };
}

uint32_t GetVendorId(const Hooks::Vulkan::DeviceDispatch& dispatch)
{
   VkPhysicalDeviceProperties properties = {};
   if (const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device); instance && instance->get_physical_device_properties)
      instance->get_physical_device_properties(dispatch.physical_device, &properties);
   return properties.vendorID;
}

uint64_t GetSwapchainKey(VkSwapchainKHR swapchain)
{
   return (uint64_t)swapchain; // A pointer or an integer, by platform
}

// The game's, also those of VK_KHR_present_id2, newer than the headers
bool HasPresentIds(const VkPresentInfoKHR& present)
{
   constexpr auto PRESENT_ID_2 = VkStructureType(1000479001);
   for (auto* structure = static_cast<const VkBaseInStructure*>(present.pNext); structure; structure = structure->pNext)
      if (structure->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR || structure->sType == PRESENT_ID_2)
         return true;
   return false;
}

#if DEVELOPMENT
// Frame generation's own Reflex, which the state's session doesn't see
void PublishProviderInfo(const Hooks::Vulkan::DeviceDispatch& dispatch, bool waited)
{
   const FG::Vulkan::LatencyInfo info = FG::Vulkan::GetLatencyInfo(dispatch);
   if (waited)
      current_sleep_ms = info.wait_ms;
   current_latency_ms = info.latency_ms;
}
#endif
} // namespace

VkSemaphore BeginPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, const Display::Swapchain::Vulkan::SwapchainInfo& swapchain, uint32_t image_index,
   std::span<const VkSemaphore> wait_semaphores)
{
   if (!IsNeeded())
      return VK_NULL_HANDLE;
   DeviceState* const state = GetStates().FindOrCreate(dispatch.device, Api::Vulkan);
   const uint64_t key = GetSwapchainKey(swapchain.swapchain);
   if (!state)
      return VK_NULL_HANDLE;
   bool changes = false;
   {
      std::scoped_lock lock(state->target_mutex);
      changes = state->swapchain != key;
      const bool is_other = changes && state->swapchain && state->window != swapchain.window && !FG::Vulkan::OwnsSwapchain(dispatch, swapchain.swapchain);
      if (is_other || state->is_presenting)
         return VK_NULL_HANDLE;
      state->swapchain = key;
      state->window = swapchain.window;
      state->is_presenting = true;
   }
   if (changes)
   {
      GetGameFrames().Forget(dispatch.device);
      state->dispatch = &dispatch;
      state->vendor_id = GetVendorId(dispatch);
      // Both are the swapchain's
      state->pacer.Stop();
      state->vulkan_reflex.SetTarget(swapchain.low_latency ? &dispatch : nullptr, swapchain.swapchain, swapchain.window);
      if (state->presents != 0)
         state->session.Retarget();
   }
   PickPlan(*state, GetConditions(dispatch, *state));
   if (state->plan.paces && !state->pacer.IsRunning() && !state->pacer.IsUnsupported())
      GetGameFrames().Forget(dispatch.device); // It starts below
   std::optional<GameFrames::Present> game_present;
   if (GetGameFrames().BeginPresent(dispatch.device, GetTimeMs()))
   {
      game_present = GetGameFrames().FindPresent(dispatch.device);
      state->game_plan = state->plan;
   }
   const std::optional<GameFrame> frame = game_present ? game_present->frame : std::nullopt;
   if (state->plan.runs_reflex)
      state->session.BeginPresent(frame && !frame->started_by_present ? std::optional(frame->reflex_id) : std::nullopt);
   if (!state->plan.paces)
      return VK_NULL_HANDLE;
   VulkanPresent present = {.dispatch = dispatch, .queue = queue, .swapchain = swapchain.swapchain, .image_index = image_index, .wait_semaphores = wait_semaphores};
   state->pacer.BeginPresent(&present, game_present ? std::optional(frame ? frame->start_ms : 0.0) : std::nullopt);
   return present.signaled;
}

void FinishPresent(const Hooks::Vulkan::DeviceDispatch& dispatch, const VkPresentInfoKHR& present)
{
   DeviceState* const state = GetStates().Find(dispatch.device);
   if (!state)
      return;
   std::unique_lock lock(state->target_mutex);
   if (!state->is_presenting || !std::ranges::contains(std::span(present.pSwapchains, present.swapchainCount), state->swapchain, &GetSwapchainKey))
      return;
   lock.unlock(); // It sleeps
   const PresentConditions conditions = GetConditions(dispatch, *state);
   const std::optional<GameFrames::Present> game_present = GetGameFrames().FindPresent(dispatch.device);
   FinishFrame(*state, conditions, game_present);
   if (game_present)
      GetGameFrames().EndPresent(dispatch.device, GetTimeMs());
#if DEVELOPMENT
   if (conditions.fg_owns_latency)
      PublishProviderInfo(dispatch, !game_present || game_present->waits);
#endif
   lock.lock();
   state->is_presenting = false;
}

void AddPresentId(const Hooks::Vulkan::DeviceDispatch& dispatch, VkPresentInfoKHR& present, VkPresentIdKHR& ids)
{
   DeviceState* const state = GetStates().Find(dispatch.device);
   if (!state)
      return;
   std::unique_lock lock(state->target_mutex);
   const uint64_t target = state->swapchain;
   lock.unlock();
   for (uint32_t i = 0; i < present.swapchainCount; i++)
   {
      if (GetSwapchainKey(present.pSwapchains[i]) != target)
         continue;
      const uint64_t id = state->vulkan_reflex.TakePresentId();
      // A game that can have its own may start with them any time, and wait for the presents by them: they'd come after Luma's higher ones. Reflex does without.
      if (id == 0 || dispatch.creation.game_present_ids || HasPresentIds(present))
         return;
      thread_local std::vector<uint64_t> values; // At every present: its memory stays
      values.assign(present.swapchainCount, 0);
      values[i] = id;
      ids = {.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .pNext = present.pNext, .swapchainCount = present.swapchainCount, .pPresentIds = values.data()};
      present.pNext = &ids;
      return;
   }
}

void OnSwapchainDestroyed(VkDevice device, VkSwapchainKHR swapchain)
{
   DeviceState* const state = GetStates().Find(device);
   if (!state)
      return;
   std::unique_lock lock(state->target_mutex);
   if (state->swapchain != GetSwapchainKey(swapchain))
      return;
   // Until all of it is gone no other swapchain's present takes the state over
   state->swapchain = 0;
   state->is_presenting = true;
   lock.unlock();
   GetGameFrames().Forget(device);
   state->pacer.Stop();
   state->vulkan_reflex.SetTarget(nullptr, VK_NULL_HANDLE, nullptr);
   lock.lock();
   state->is_presenting = false;
}

void ReleaseDeviceObjects(VkDevice device)
{
   GetGameFrames().Forget(device);
   GetStates().Erase(device);
}

void CountGameCall()
{
   VulkanReflex::CountGameCall();
}
} // namespace Vulkan
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
