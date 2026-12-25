#include "Effects/LowLatency/Vulkan/VulkanReflex.hpp"

#include <atomic>
#include <utility>

namespace Luma {
namespace Effects {
namespace LowLatency {
namespace {
std::atomic<uint32_t> game_calls = 0;
} // namespace

void VulkanReflex::CountGameCall()
{
   game_calls++;
}

VulkanReflex::~VulkanReflex()
{
   SetTarget(nullptr, VK_NULL_HANDLE, nullptr);
}

void VulkanReflex::SetTarget(const Hooks::Vulkan::DeviceDispatch* new_dispatch, VkSwapchainKHR new_swapchain, HWND new_window)
{
   if (semaphore != VK_NULL_HANDLE)
   {
      // One the driver may still signal is left to the device
      uint64_t value = 0;
      if (dispatch->functions.GetSemaphoreCounterValue(dispatch->device, semaphore, &value) != VK_SUCCESS || value >= sleep_value)
         dispatch->functions.DestroySemaphore(dispatch->device, semaphore, nullptr);
   }
   dispatch = new_dispatch;
   swapchain = new_swapchain;
   window = new_window;
   semaphore = VK_NULL_HANDLE;
   sleep_value = 0;
   mode = Mode::Off;
   slept = false;
   id_offset = 0;
   last_game_id = 0;
   marked_frame_id = 0;
   if (!dispatch)
      return;
   const VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
   const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch->functions;
   if (!functions.SetLatencySleepModeNV || !functions.LatencySleepNV || !functions.SetLatencyMarkerNV || !functions.GetLatencyTimingsNV || !functions.WaitSemaphores ||
      !functions.GetSemaphoreCounterValue || functions.CreateSemaphore(dispatch->device, &info, nullptr, &semaphore) != VK_SUCCESS)
      semaphore = VK_NULL_HANDLE;
}

std::optional<uint64_t> VulkanReflex::GetPresentId(uint64_t game_id)
{
   const uint64_t frame_id = std::exchange(marked_frame_id, 0);
   if (game_id != 0)
      last_game_id = game_id;
   // The game's have to keep counting up: none of Luma's in between
   if (last_game_id != 0 || frame_id == 0)
      return std::nullopt;
   return frame_id;
}

std::optional<ReflexSleepStatus> VulkanReflex::GetSleepStatus()
{
   if (semaphore == VK_NULL_HANDLE)
      return std::nullopt;
   return ReflexSleepStatus{.low_latency = mode != Mode::Off, .game_sleep = slept};
}

bool VulkanReflex::SetMode(Mode new_mode)
{
   if (semaphore == VK_NULL_HANDLE)
      return false;
   const VkLatencySleepModeInfoNV info = {
      .sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV,
      .lowLatencyMode = new_mode != Mode::Off,
      .lowLatencyBoost = new_mode == Mode::OnBoost,
   };
   if (dispatch->functions.SetLatencySleepModeNV(dispatch->device, swapchain, &info) != VK_SUCCESS)
      return false;
   mode = new_mode;
   return true;
}

void VulkanReflex::Sleep()
{
   constexpr uint64_t MAX_WAIT_NS = 100'000'000;
   const Hooks::Vulkan::DeviceFunctions& functions = dispatch->functions;
   // After a wait that took too long: none until the driver is done with it, so a hang can't slow every frame down
   uint64_t value = 0;
   if (functions.GetSemaphoreCounterValue(dispatch->device, semaphore, &value) != VK_SUCCESS || value < sleep_value)
      return;
   const VkLatencySleepInfoNV info = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, .signalSemaphore = semaphore, .value = sleep_value + 1};
   {
      // The driver may do it through NVAPI
      const SleepWatch::OwnSleep own;
      if (functions.LatencySleepNV(dispatch->device, swapchain, &info) != VK_SUCCESS)
         return;
   }
   sleep_value++;
   slept = true;
   const VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &semaphore, .pValues = &sleep_value};
   functions.WaitSemaphores(dispatch->device, &wait, MAX_WAIT_NS);
}

void VulkanReflex::Mark(ReflexMarker marker, uint64_t frame_id)
{
   if (marker == ReflexMarker::SimulationStart)
   {
      // The game's next present is expected to count up by one
      id_offset = last_game_id != 0 ? frame_id - (last_game_id + 1) : 0;
      marked_frame_id = frame_id;
      last_frame_id = frame_id;
   }
   PclStats::Mark(marker, frame_id);
   // The extension has no marker for it
   if (marker == ReflexMarker::LatencyPing)
      return;
   const VkSetLatencyMarkerInfoNV info = {
      .sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV,
      .presentID = frame_id - id_offset,
      .marker = VkLatencyMarkerNV(marker), // The same values
   };
   dispatch->functions.SetLatencyMarkerNV(dispatch->device, swapchain, &info);
}

std::vector<ReflexFrameReport> VulkanReflex::GetReports()
{
   std::vector<ReflexFrameReport> reports;
   if (semaphore == VK_NULL_HANDLE)
      return reports;
   VkGetLatencyMarkerInfoNV info = {.sType = VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV};
   dispatch->functions.GetLatencyTimingsNV(dispatch->device, swapchain, &info);
   std::vector<VkLatencyTimingsFrameReportNV> timings(info.timingCount, {.sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV});
   if (timings.empty())
      return reports;
   info.pTimings = timings.data();
   dispatch->functions.GetLatencyTimingsNV(dispatch->device, swapchain, &info);
   for (uint32_t i = 0; i < info.timingCount && i < timings.size(); i++)
   {
      const VkLatencyTimingsFrameReportNV& frame = timings[i];
      const uint64_t frame_id = frame.presentID + id_offset;
      // Only Luma's own: another owner is found by its calls
      if (frame.presentID == 0 || frame_id <= ReflexSession::FIRST_FRAME_ID || frame_id > last_frame_id)
         continue;
      const bool timed = frame.simStartTimeUs != 0 && frame.gpuRenderEndTimeUs > frame.simStartTimeUs;
      reports.push_back({
         .frame_id = frame_id,
         .latency_ms = timed ? double(frame.gpuRenderEndTimeUs - frame.simStartTimeUs) / 1000.0 : 0.0,
         .gpu_ms = frame.gpuRenderEndTimeUs > frame.gpuRenderStartTimeUs ? double(frame.gpuRenderEndTimeUs - frame.gpuRenderStartTimeUs) / 1000.0 : 0.0,
      });
   }
   return reports;
}

bool VulkanReflex::WatchOtherSleeps()
{
   SleepWatch::InstallVulkan();
   return true; // The extension's calls are always seen
}

uint32_t VulkanReflex::GetOtherSleeps()
{
   return game_calls + SleepWatch::GetOtherSleeps();
}
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
