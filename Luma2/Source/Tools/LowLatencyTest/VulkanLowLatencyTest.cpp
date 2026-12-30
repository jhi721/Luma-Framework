// Core's low latency on Vulkan (Effects/LowLatency/Vulkan) against a fake driver: Reflex through VK_NV_low_latency2, and the frame pacer's
// submissions and fences on a simulated GPU, and which of a game's windows gets them. No Vulkan call leaves this process.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include "Compatibility/CompatibilityModule.hpp"
#include "Display/D3D11/D3D12SwapchainProxy.hpp"
#include "Display/Vulkan/VulkanPresentSemaphores.hpp"
#include "Effects/FrameGeneration/D3D12/D3D12FrameGenerationModule.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGeneration.hpp"
#include "Effects/LowLatency/LowLatencyKeys.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Effects/LowLatency/NvapiReflex.hpp"
#include "Effects/LowLatency/PresentPacer.hpp"
#include "Effects/LowLatency/Vulkan/VulkanFrameEnds.hpp"
#include "Effects/LowLatency/Vulkan/VulkanLowLatency.hpp"
#include "Effects/LowLatency/Vulkan/VulkanReflex.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Trace/Trace.hpp"

using namespace Luma::Effects::LowLatency;
using namespace Luma;

// The queues of these tests all have graphics
uint32_t Hooks::Vulkan::FindQueueFamily(VkQueue)
{
   return 0;
}

namespace {
int failures = 0;

void Check(bool passed, const char* what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what);
   failures += passed ? 0 : 1;
}

// ---- The driver ----

constexpr double GPU_MS = 8.0;

struct Driver
{
   std::mutex mutex;
   uint64_t next_handle = 1;
   std::string errors;
   // Timeline semaphores have their value, binary ones whether they're signaled
   std::map<uint64_t, uint64_t> semaphores;
   std::map<uint64_t, double> fence_ends; // 0 while not submitted
   double gpu_end_ms = 0.0;
   uint32_t submits = 0;
   bool lost = false;

   bool hangs = false; // The sleeps aren't signaled
   uint32_t sleeps = 0;
   uint64_t slept_swapchain = 0; // The last one
   uint32_t waits = 0;
   std::vector<uint32_t> modes;
   std::vector<VkSetLatencyMarkerInfoNV> markers;
   std::vector<VkLatencyTimingsFrameReportNV> timings;
   std::function<void()> on_counter_read; // Once, after the next one
   std::function<void()> on_wait; // Once, in the next sleep
   std::string calls; // Of the sleeps, the presents' and simulations' starts, and frame generation's waits
} driver;

template <typename Handle>
Handle ToHandle(uint64_t value)
{
   return (Handle)value;
}

VkResult VKAPI_CALL CreateSemaphoreFake(VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* semaphore)
{
   std::scoped_lock lock(driver.mutex);
   *semaphore = ToHandle<VkSemaphore>(driver.next_handle);
   driver.semaphores[driver.next_handle++] = 0;
   return VK_SUCCESS;
}

void VKAPI_CALL DestroySemaphoreFake(VkDevice, VkSemaphore semaphore, const VkAllocationCallbacks*)
{
   std::scoped_lock lock(driver.mutex);
   driver.semaphores.erase((uint64_t)semaphore);
}

VkResult VKAPI_CALL GetSemaphoreCounterValue(VkDevice, VkSemaphore semaphore, uint64_t* value)
{
   *value = driver.semaphores.at((uint64_t)semaphore);
   if (const std::function<void()> run = std::exchange(driver.on_counter_read, nullptr))
      run();
   return VK_SUCCESS;
}

VkResult VKAPI_CALL WaitSemaphores(VkDevice, const VkSemaphoreWaitInfo* info, uint64_t)
{
   driver.waits++;
   if (const std::function<void()> run = std::exchange(driver.on_wait, nullptr))
      run();
   return driver.semaphores.at((uint64_t)info->pSemaphores[0]) >= info->pValues[0] ? VK_SUCCESS : VK_TIMEOUT;
}

VkResult VKAPI_CALL SetLatencySleepMode(VkDevice, VkSwapchainKHR, const VkLatencySleepModeInfoNV* info)
{
   driver.modes.push_back(info->lowLatencyMode + info->lowLatencyBoost);
   return VK_SUCCESS;
}

VkResult VKAPI_CALL LatencySleep(VkDevice, VkSwapchainKHR swapchain, const VkLatencySleepInfoNV* info)
{
   uint64_t& value = driver.semaphores.at((uint64_t)info->signalSemaphore);
   if (info->value <= value)
      driver.errors += "a sleep's value doesn't count up; ";
   if (!driver.hangs)
      value = info->value;
   driver.sleeps++;
   driver.calls += "sleep ";
   driver.slept_swapchain = (uint64_t)swapchain;
   return VK_SUCCESS;
}

void VKAPI_CALL SetLatencyMarker(VkDevice, VkSwapchainKHR, const VkSetLatencyMarkerInfoNV* info)
{
   driver.markers.push_back(*info);
   const auto id = std::to_string(info->presentID - ReflexSession::FIRST_FRAME_ID);
   if (info->marker == VK_LATENCY_MARKER_SIMULATION_START_NV)
      driver.calls += "sim" + id + " ";
   if (info->marker == VK_LATENCY_MARKER_PRESENT_START_NV)
      driver.calls += "present" + id + " ";
}

void VKAPI_CALL GetLatencyTimings(VkDevice, VkSwapchainKHR, VkGetLatencyMarkerInfoNV* info)
{
   if (info->pTimings)
      std::copy_n(driver.timings.begin(), info->timingCount, info->pTimings);
   else
      info->timingCount = uint32_t(driver.timings.size());
}

VkResult VKAPI_CALL CreateFenceFake(VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* fence)
{
   std::scoped_lock lock(driver.mutex);
   *fence = ToHandle<VkFence>(driver.next_handle);
   driver.fence_ends[driver.next_handle++] = 0.0;
   return VK_SUCCESS;
}

void VKAPI_CALL DestroyFenceFake(VkDevice, VkFence fence, const VkAllocationCallbacks*)
{
   std::scoped_lock lock(driver.mutex);
   if (driver.fence_ends.at((uint64_t)fence) > GetTimeMs())
      driver.errors += "a fence is destroyed in use; ";
   driver.fence_ends.erase((uint64_t)fence);
}

VkResult VKAPI_CALL ResetFences(VkDevice, uint32_t, const VkFence* fences)
{
   std::scoped_lock lock(driver.mutex);
   double& end_ms = driver.fence_ends.at((uint64_t)fences[0]);
   if (end_ms > GetTimeMs())
      driver.errors += "a fence is reset in use; ";
   end_ms = 0.0;
   return VK_SUCCESS;
}

VkResult VKAPI_CALL WaitForFences(VkDevice, uint32_t, const VkFence* fences, VkBool32, uint64_t timeout_ns)
{
   const double limit_ms = GetTimeMs() + double(timeout_ns) / 1e6;
   double end_ms = 0.0;
   {
      std::scoped_lock lock(driver.mutex);
      if (driver.lost)
         return VK_ERROR_DEVICE_LOST;
      end_ms = driver.fence_ends.at((uint64_t)fences[0]);
      if (end_ms == 0.0) // Not submitted: a driver waits until the timeout
      {
         if (timeout_ns != 0)
            driver.errors += "a wait for a fence that wasn't submitted; ";
         return VK_TIMEOUT;
      }
   }
   while (GetTimeMs() < std::min(end_ms, limit_ms)) // One is at most 100 ms
      SleepUntil(std::min(end_ms, limit_ms));
   return end_ms <= limit_ms ? VK_SUCCESS : VK_TIMEOUT;
}

VkResult VKAPI_CALL QueueSubmit(VkQueue, uint32_t, const VkSubmitInfo* submit, VkFence fence)
{
   std::scoped_lock lock(driver.mutex);
   for (uint32_t i = 0; i < submit->waitSemaphoreCount; i++)
   {
      if (std::exchange(driver.semaphores.at((uint64_t)submit->pWaitSemaphores[i]), 0) != 1)
         driver.errors += "a wait for a semaphore nobody signals; ";
   }
   for (uint32_t i = 0; i < submit->signalSemaphoreCount; i++)
   {
      if (std::exchange(driver.semaphores.at((uint64_t)submit->pSignalSemaphores[i]), 1) != 0)
         driver.errors += "a semaphore is signaled twice; ";
   }
   driver.gpu_end_ms = std::max(driver.gpu_end_ms, GetTimeMs()) + GPU_MS;
   driver.fence_ends.at((uint64_t)fence) = driver.gpu_end_ms;
   driver.submits++;
   return VK_SUCCESS;
}

void SetFakes(Hooks::Vulkan::DeviceDispatch& dispatch)
{
   dispatch.functions.QueueSubmit = QueueSubmit;
   dispatch.functions.CreateSemaphore = CreateSemaphoreFake;
   dispatch.functions.DestroySemaphore = DestroySemaphoreFake;
   dispatch.functions.GetSemaphoreCounterValue = GetSemaphoreCounterValue;
   dispatch.functions.WaitSemaphores = WaitSemaphores;
   dispatch.functions.SetLatencySleepModeNV = SetLatencySleepMode;
   dispatch.functions.LatencySleepNV = LatencySleep;
   dispatch.functions.SetLatencyMarkerNV = SetLatencyMarker;
   dispatch.functions.GetLatencyTimingsNV = GetLatencyTimings;
   dispatch.functions.CreateFence = CreateFenceFake;
   dispatch.functions.DestroyFence = DestroyFenceFake;
   dispatch.functions.ResetFences = ResetFences;
   dispatch.functions.WaitForFences = WaitForFences;
}

struct FakeDispatch : Hooks::Vulkan::DeviceDispatch
{
   FakeDispatch() { SetFakes(*this); }
};

// ---- Reflex ----

struct Reflex
{
   FakeDispatch dispatch;
   VulkanReflex backend;
   ReflexSession session{backend, false};
   uint64_t present_id = 0;

   Reflex()
   {
      driver.sleeps = driver.waits = 0;
      driver.modes.clear();
      driver.markers.clear();
      backend.SetTarget(&dispatch, ToHandle<VkSwapchainKHR>(77), nullptr);
   }

   void Present()
   {
      session.BeginPresent();
      present_id = backend.TakePresentId();
      session.FinishPresent(Mode::On);
   }

   void Detect()
   {
      for (uint32_t i = 0; i < ReflexSession::DETECTION_PRESENTS; i++)
         Present();
   }

   // The present markers' IDs of the last frame
   uint64_t GetMarkedPresent() const
   {
      uint64_t id = 0;
      for (const VkSetLatencyMarkerInfoNV& marker : driver.markers)
         if (marker.marker == VK_LATENCY_MARKER_PRESENT_START_NV)
            id = marker.presentID;
      return id;
   }
};

void TestReflex()
{
   {
      Reflex reflex;
      reflex.Detect();
      Check(driver.modes.empty() && driver.sleeps == 0 && driver.markers.empty() && !reflex.present_id, "Reflex: the driver isn't touched while watching for the game's");
      reflex.Present();
      Check(driver.modes == std::vector{1u} && driver.sleeps == 1 && driver.waits == 1 && !reflex.present_id, "Reflex: the first frame sets the mode and sleeps");
      reflex.Present();
      const uint64_t first = reflex.present_id;
      Check(first != 0 && first == reflex.GetMarkedPresent(), "Reflex: the present has its markers' ID");
      reflex.Present();
      Check(reflex.present_id == first + 1 && reflex.present_id == reflex.GetMarkedPresent(), "Reflex: the IDs count up");
      Check(driver.markers.size() == 2 + 6 + 6 && driver.sleeps == 3, "Reflex: six markers and a sleep per frame");

      // The driver tells the low half of the IDs
      VkLatencyTimingsFrameReportNV timing = {.presentID = uint32_t(first), .simStartTimeUs = 1000, .gpuRenderStartTimeUs = 4000, .gpuRenderEndTimeUs = 9000};
      driver.timings = {timing, {.presentID = 500}, {}};
      const std::vector<ReflexFrameReport> reports = reflex.backend.GetReports();
      driver.timings.clear();
      Check(reports.size() == 1 && reports[0].frame_id == first && reports[0].latency_ms == 8.0 && reports[0].gpu_ms == 5.0, "Reflex: the driver's reports of Luma's frames");

      driver.hangs = true;
      reflex.Present();
      const uint32_t waits = driver.waits;
      for (int i = 0; i < 10; i++)
         reflex.Present();
      Check(driver.waits == waits && reflex.session.GetState() == ReflexState::Running, "Reflex: a sleep that never ends is waited for once");
      driver.hangs = false;
      for (auto& [semaphore, value] : driver.semaphores)
         value = 1000;
      reflex.backend.SetTarget(&reflex.dispatch, ToHandle<VkSwapchainKHR>(78), nullptr);
      Check(driver.semaphores.size() == 1, "Reflex: another swapchain, the last one's semaphore is destroyed");
      reflex.session.Restart();
      driver.modes.clear();
      const uint32_t sleeps = driver.sleeps;
      reflex.Present();
      Check(driver.modes == std::vector{1u} && driver.sleeps == sleeps + 1, "Reflex: another swapchain gets the mode at once");

      for (int i = 0; i < 2000; i++)
         reflex.Present();
      Check(reflex.session.GetState() == ReflexState::Running && !reflex.session.IsOverridden(), "Reflex: it keeps running");
      VulkanReflex::CountGameCall();
      reflex.Present();
      const uint32_t last = driver.sleeps;
      reflex.Present();
      Check(reflex.session.GetState() == ReflexState::Other && driver.sleeps == last, "Reflex: the game's own call stops Luma's");
   }
   Check(driver.semaphores.empty(), "Reflex: nothing is left");

   {
      Reflex reflex;
      reflex.dispatch.functions.LatencySleepNV = nullptr;
      reflex.backend.SetTarget(&reflex.dispatch, ToHandle<VkSwapchainKHR>(77), nullptr);
      reflex.Present();
      Reflex without;
      without.backend.SetTarget(nullptr, ToHandle<VkSwapchainKHR>(77), nullptr);
      without.Present();
      Check(reflex.session.GetState() == ReflexState::Unsupported && without.session.GetState() == ReflexState::Unsupported,
         "Reflex: unsupported without the extension, or a swapchain made for it");
   }
}

// ---- Pacer ----

void TestPacer()
{
   constexpr uint32_t IMAGES = 3;
   const FakeDispatch dispatch;
   PresentPacer pacer;
   VkSemaphore rendered = VK_NULL_HANDLE;
   const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   dispatch.functions.CreateSemaphore(VK_NULL_HANDLE, &info, nullptr, &rendered);
   bool replaced = true;
   bool consumed = true;
   std::set<VkSemaphore> used;
   const auto present = [&](uint32_t image) {
      SleepUntil(GetTimeMs() + 2.0); // The CPU's frame
      VulkanPresent frame = {.dispatch = dispatch, .image_index = image, .wait_semaphores = {&rendered, 1}};
      {
         std::scoped_lock lock(driver.mutex);
         driver.semaphores.at((uint64_t)rendered) = 1;
      }
      pacer.BeginPresent(&frame);
      replaced &= frame.signaled != VK_NULL_HANDLE;
      used.insert(frame.signaled);
      {
         // The present takes it
         std::scoped_lock lock(driver.mutex);
         consumed &= !frame.signaled || driver.semaphores.at((uint64_t)rendered) == 0;
         driver.semaphores.at((uint64_t)(frame.signaled ? frame.signaled : rendered)) = 0;
      }
      pacer.FinishPresent();
   };
   // Medians: with every core busy, Windows can keep this thread from running for 300 ms in some of the frames, which no pacer can help
   std::vector<double> frames_ms, queued_ms;
   for (uint32_t i = 0; i < 60; i++)
   {
      const double start_ms = GetTimeMs();
      present(i % IMAGES);
      frames_ms.push_back(GetTimeMs() - start_ms);
      std::scoped_lock lock(driver.mutex);
      queued_ms.push_back(driver.gpu_end_ms - GetTimeMs());
   }
   std::ranges::nth_element(frames_ms, frames_ms.begin() + 30);
   std::ranges::nth_element(queued_ms, queued_ms.begin() + 30);
   std::printf("       paced: %.2f ms latency, the median frame takes %.2f ms and leaves %.2f ms of work\n", pacer.GetLatencyMs(), frames_ms[30], queued_ms[30]);
   Check(!pacer.IsUnsupported() && driver.submits == 60 && replaced && used.size() == IMAGES, "pacer: a submission per present, with a semaphore per image");
   Check(queued_ms[30] < GPU_MS && frames_ms[30] < GPU_MS * 1.5, "pacer: the queue stays short, and the GPU busy");
   pacer.Stop();
   Check(driver.fence_ends.empty(), "pacer: stopped, its fences are destroyed after the GPU's end");
   Check(driver.semaphores.size() == 1 + IMAGES, "pacer: stopped, a present can still wait for its semaphores");
   Display::Swapchain::Vulkan::DestroyPresentSemaphores(dispatch.device, VK_NULL_HANDLE);
   Check(driver.semaphores.size() == 1, "pacer: they're gone with the swapchain");
   used.clear();
   for (uint32_t i = 0; i < 10; i++)
      present(i % IMAGES);
   Check(driver.submits == 70 && replaced && used.size() == IMAGES, "pacer: started again for another swapchain");
   Check(consumed, "pacer: it waits for the game's work, in place of the present");
   {
      // Longer than the watcher's look at its stop event
      std::scoped_lock lock(driver.mutex);
      driver.gpu_end_ms = GetTimeMs() + 150.0;
   }
   present(0);
   pacer.Stop();
   Check(driver.fence_ends.empty() && driver.errors.empty(), "pacer: stopped in a long frame, it waits for its end");
   for (uint32_t i = 0; i < 3; i++)
      present(i);
   {
      std::scoped_lock lock(driver.mutex);
      driver.lost = true;
   }
   std::this_thread::sleep_for(std::chrono::milliseconds(100));
   for (uint32_t i = 0; i < 12; i++)
      present(i % IMAGES);
   pacer.Stop();
   Check(driver.fence_ends.empty(), "pacer: a lost device doesn't hang it");
   Display::Swapchain::Vulkan::DestroyPresentSemaphores(dispatch.device, VK_NULL_HANDLE);
   dispatch.functions.DestroySemaphore(VK_NULL_HANDLE, rendered, nullptr);
}

// ---- Windows ----

struct
{
   Mode mode = Mode::On;
   uint64_t provider_swapchain = 0; // Frame generation's, which has its own Reflex
   uint64_t provider_starts = 0; // Of frames, by the game's call
   bool generates = false; // Frame generation is on
   bool provider_limits = false; // It has no Reflex, but the frame rate limit
} game;

// A device whose windows can be presented on several threads, each with its own vkQueuePresentKHR
struct GameDevice
{
   FakeDispatch dispatch;

   explicit GameDevice(uint64_t handle)
   {
      dispatch.device = ToHandle<VkDevice>(handle);
      driver.sleeps = 0;
      driver.lost = false;
      driver.markers.clear();
      game = {};
   }

   ~GameDevice()
   {
      Effects::LowLatency::Vulkan::ReleaseDeviceObjects(dispatch.device);
      Display::Swapchain::Vulkan::DestroyPresentSemaphores(dispatch.device);
   }

   void Begin(uint64_t swapchain, uint64_t window, bool low_latency = true)
   {
      const Display::Swapchain::Vulkan::SwapchainInfo info = {
         .swapchain = ToHandle<VkSwapchainKHR>(swapchain), .device = dispatch.device, .window = ToHandle<HWND>(window), .low_latency = low_latency};
      const VkSemaphore signaled = Effects::LowLatency::Vulkan::BeginPresent(dispatch, VK_NULL_HANDLE, info, 0, {});
      std::scoped_lock lock(driver.mutex);
      if (signaled)
         driver.semaphores.at((uint64_t)signaled) = 0; // The present waits for it
   }

   void Finish(uint64_t swapchain)
   {
      const VkSwapchainKHR handle = ToHandle<VkSwapchainKHR>(swapchain);
      Effects::LowLatency::Vulkan::FinishPresent(dispatch, {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .swapchainCount = 1, .pSwapchains = &handle});
   }

   // Long enough for Reflex to start
   void Play(uint64_t swapchain, uint64_t window, bool low_latency = true)
   {
      for (uint32_t i = 0; i < ReflexSession::DETECTION_PRESENTS + 2; i++)
      {
         Begin(swapchain, window, low_latency);
         Finish(swapchain);
      }
   }
};

Activity GetActivity()
{
   return Effects::LowLatency::GetRuntimeInfo().activity;
}

void TestWindows()
{
   constexpr uint64_t MAIN = 501, OTHER = 502, MAIN_WINDOW = 1, OTHER_WINDOW = 2;
   {
      GameDevice device(41);
      device.Play(MAIN, MAIN_WINDOW);
      Check(GetActivity() == Activity::Reflex && driver.slept_swapchain == MAIN, "windows: Reflex on the first one");
      const uint32_t sleeps = driver.sleeps;
      device.Begin(MAIN, MAIN_WINDOW);
      device.Begin(OTHER, OTHER_WINDOW);
      device.Finish(OTHER);
      const bool waited = driver.sleeps == sleeps;
      device.Finish(MAIN);
      Check(waited && driver.sleeps == sleeps + 1, "windows: another one's present during the main one's doesn't end it");
      device.Finish(MAIN);
      Check(driver.sleeps == sleeps + 1, "windows: one sleep per present");
   }
   {
      GameDevice device(42);
      device.Play(MAIN, MAIN_WINDOW, false);
      Check(GetActivity() == Activity::Pacer && driver.sleeps == 0, "windows: Luma's pacer on a swapchain made without Reflex");
      device.Play(MAIN + 10, MAIN_WINDOW);
      Check(GetActivity() == Activity::Reflex && driver.sleeps != 0, "windows: Reflex on the next one, made for it");
      const uint32_t sleeps = driver.sleeps;
      device.Play(MAIN + 20, MAIN_WINDOW, false);
      Check(GetActivity() == Activity::Pacer && driver.sleeps == sleeps, "windows: the pacer again without");
   }
   {
      // Development builds mark the frames with the setting off too
      GameDevice device(43);
      game.mode = Mode::Off;
      device.Play(MAIN, MAIN_WINDOW);
      const size_t markers = driver.markers.size();
      device.Play(MAIN + 10, MAIN_WINDOW, false);
      Check(markers != 0 && driver.markers.size() == markers && GetActivity() == Activity::Off, "windows: no markers on a swapchain made without Reflex");
   }
   {
      GameDevice device(44);
      device.Play(OTHER, OTHER_WINDOW);
      const uint32_t sleeps = driver.sleeps;
      game.provider_swapchain = MAIN;
      device.Play(OTHER, OTHER_WINDOW);
      Check(GetActivity() == Activity::FrameGeneration && driver.sleeps == sleeps, "windows: no sleep on another one with frame generation's Reflex on");
      game.mode = Mode::Off;
      device.Play(MAIN, MAIN_WINDOW);
      Check(GetActivity() == Activity::Off, "windows: off is frame generation's too, while it doesn't generate");
      const auto get_reason = [] { return Settings::Compatibility::GetDisabledReason(Effects::LowLatency::Keys::MODE.key, int32_t(Mode::Off)); };
      game.generates = true;
      device.Play(MAIN, MAIN_WINDOW);
      Check(GetActivity() == Activity::FrameGeneration && Effects::LowLatency::GetMode() == Mode::On && get_reason(), "windows: off can't be picked while it does, and counts as on");
      game.mode = Mode::OnBoost;
      Check(Effects::LowLatency::GetMode() == Mode::OnBoost, "windows: with the boost it stays so");
      game.mode = Mode::Off;
      game.provider_swapchain = 0; // FSR's and the helper's have none of their own
      Check(Effects::LowLatency::GetMode() == Mode::Off && !get_reason(), "windows: off with one that has no latency reduction");
      game.provider_swapchain = MAIN;
      game.generates = false;
      game.mode = Mode::On;
      device.Play(MAIN, MAIN_WINDOW);
      game.provider_swapchain = 0; // Its Reflex, not the swapchain
      device.Play(MAIN, MAIN_WINDOW);
      Check(driver.sleeps != sleeps && driver.slept_swapchain == MAIN, "windows: frame generation's takes the place of one that was first");
   }
   {
      GameDevice device(45);
      device.Play(MAIN, MAIN_WINDOW);
      const uint64_t handles = driver.next_handle;
      bool read = false;
      driver.on_counter_read = [&] {
         read = true;
         device.Begin(OTHER, OTHER_WINDOW); // As from its thread
      };
      Effects::LowLatency::Vulkan::OnSwapchainDestroyed(device.dispatch.device, ToHandle<VkSwapchainKHR>(MAIN));
      driver.on_counter_read = nullptr;
      Check(read && driver.next_handle == handles, "windows: no other one takes over what a destroyed swapchain still leaves");
      device.Play(OTHER, OTHER_WINDOW);
      Check(GetActivity() == Activity::Reflex && driver.slept_swapchain == OTHER, "windows: the next one does after it");
   }
   {
      GameDevice first(46), second(47);
      first.Play(MAIN, MAIN_WINDOW);
      second.Play(MAIN, OTHER_WINDOW);
      const uint32_t sleeps = driver.sleeps;
      second.Begin(MAIN, OTHER_WINDOW);
      Effects::LowLatency::Vulkan::OnSwapchainDestroyed(first.dispatch.device, ToHandle<VkSwapchainKHR>(MAIN));
      second.Finish(MAIN);
      Check(driver.sleeps == sleeps + 1, "windows: a destroyed swapchain leaves another device's with an equal handle alone");
   }
   Check(driver.semaphores.empty() && driver.fence_ends.empty(), "windows: nothing is left");
}

// The waits in the game's call (StartGameFrame), which is on this thread as its presents are on another
void TestGameStart()
{
   constexpr uint64_t MAIN = 601, WINDOW = 1;
   const auto present = [](GameDevice& device, uint64_t swapchain, bool low_latency = true) {
      std::thread([&] {
         device.Begin(swapchain, WINDOW, low_latency);
         device.Finish(swapchain);
      }).join();
   };
   const auto play = [&](GameDevice& device, uint64_t swapchain, bool low_latency = true) {
      for (uint32_t i = 0; i < ReflexSession::DETECTION_PRESENTS + 5; i++)
      {
         StartGameFrame();
         present(device, swapchain, low_latency);
      }
      driver.calls.clear();
   };
   {
      GameDevice device(61);
      device.Play(MAIN, WINDOW);
      driver.calls.clear();
      present(device, MAIN);
      Check(driver.calls.starts_with("present") && driver.calls.contains("sleep sim"), "game start: a game that doesn't call sleeps after its presents");
      play(device, MAIN);
      const uint32_t sleeps = driver.sleeps;
      StartGameFrame();
      const uint64_t id = driver.markers.back().presentID;
      const std::string called = std::exchange(driver.calls, "");
      Check(called == "sleep sim" + std::to_string(id - ReflexSession::FIRST_FRAME_ID) + " " && driver.sleeps == sleeps + 1, "game start: the call sleeps, then starts the simulation");
      StartGameFrame();
      driver.calls.clear();
      device.Begin(MAIN, WINDOW); // As a job of the backend's that the game's thread takes over
      const VkSwapchainKHR handle = ToHandle<VkSwapchainKHR>(MAIN);
      VkPresentInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .swapchainCount = 1, .pSwapchains = &handle};
      VkPresentIdKHR ids = {};
      Effects::LowLatency::Vulkan::AddPresentId(device.dispatch, info, ids);
      Check(info.pNext == &ids && ids.pPresentIds[0] == id, "game start: the present has its own frame's ID, with the next one started already");
      device.Finish(MAIN);
      Check(driver.calls == "present" + std::to_string(id - ReflexSession::FIRST_FRAME_ID) + " " && Effects::LowLatency::GetRuntimeInfo().waits_at_game_start, "game start: and doesn't sleep");
      present(device, MAIN);
      driver.calls.clear();
      present(device, MAIN);
      Check(driver.calls.contains("sleep sim") && !Effects::LowLatency::GetRuntimeInfo().waits_at_game_start, "game start: a present without a call sleeps again");
      play(device, MAIN);

      // The swapchain is destroyed on the presenting thread while the game's sleeps
      std::atomic<bool> gone = false;
      bool lived = false;
      std::jthread other;
      driver.on_wait = [&] {
         other = std::jthread([&] {
            Effects::LowLatency::Vulkan::OnSwapchainDestroyed(device.dispatch.device, handle);
            gone = true;
         });
         std::this_thread::sleep_for(std::chrono::milliseconds(20));
         lived = !gone;
      };
      StartGameFrame();
      other.join();
      Check(lived && gone && driver.semaphores.empty(), "game start: a swapchain goes after the sleep on it");
      driver.calls.clear();
      StartGameFrame();
      Check(driver.calls.empty(), "game start: without a swapchain the call does nothing");
      play(device, MAIN + 1);
      StartGameFrame();
      Check(driver.calls.starts_with("sleep") && driver.slept_swapchain == MAIN + 1, "game start: the next one has the sleep in the call again");
      present(device, MAIN + 1);

      lived = false;
      gone = false;
      driver.on_wait = [&] {
         other = std::jthread([&] {
            Effects::LowLatency::Vulkan::ReleaseDeviceObjects(device.dispatch.device);
            gone = true;
         });
         std::this_thread::sleep_for(std::chrono::milliseconds(20));
         lived = !gone;
      };
      StartGameFrame();
      other.join();
      Check(lived && gone, "game start: nor does the device before it");
      StartGameFrame();
   }
   {
      GameDevice device(62);
      play(device, MAIN);
      game.provider_swapchain = MAIN;
      play(device, MAIN);
      const uint64_t starts = game.provider_starts;
      StartGameFrame();
      const std::string called = driver.calls;
      present(device, MAIN);
      Check(called == "provider " && game.provider_starts == starts + 1, "game start: frame generation with its own Reflex waits in the call, alone");
      game.provider_swapchain = 0;
      game.provider_limits = true;
      play(device, MAIN);
      StartGameFrame();
      Check(driver.calls.starts_with("provider sleep sim"), "game start: its limit comes before Luma's sleep");
      present(device, MAIN);
   }
   {
      GameDevice device(63);
      play(device, MAIN, false);
      uint32_t submits = 0;
      double called_ms = 0.0, presented_ms = 0.0;
      for (int i = -30; i < 30; i++)
      {
         if (i == 0)
         {
            submits = driver.submits;
            called_ms = presented_ms = 0.0;
         }
         SleepUntil(driver.gpu_end_ms - GPU_MS * 2.0); // The game's own limit of the frames in flight
         const double start_ms = GetTimeMs();
         StartGameFrame();
         const double middle_ms = GetTimeMs();
         present(device, MAIN, false);
         called_ms += middle_ms - start_ms;
         presented_ms += GetTimeMs() - middle_ms;
      }
      std::printf("       paced in the call: %.2f ms in the calls, %.2f in the presents\n", called_ms / 30.0, presented_ms / 30.0);
      Check(GetActivity() == Activity::Pacer && driver.submits == submits + 30 && called_ms > GPU_MS * 30.0 * 0.4 && presented_ms < called_ms, "game start: Luma's pacer waits in the call");
   }
}
} // namespace

// NvapiReflex.cpp's, which needs the hooks and NVAPI
SleepWatch::OwnSleep::OwnSleep() = default;
SleepWatch::OwnSleep::~OwnSleep() = default;

bool SleepWatch::InstallVulkan()
{
   return true;
}

uint32_t SleepWatch::GetOtherSleeps()
{
   return 0;
}

bool Luma::Effects::LowLatency::IsSmoothMotionLoaded()
{
   return false;
}

void NvapiReflex::SetTarget(IUnknown*, HWND) {}

std::optional<ReflexSleepStatus> NvapiReflex::GetSleepStatus()
{
   return std::nullopt;
}

bool NvapiReflex::SetMode(Mode)
{
   return false;
}

void NvapiReflex::Sleep() {}

void NvapiReflex::Mark(ReflexMarker, uint64_t) {}

std::vector<ReflexFrameReport> NvapiReflex::GetReports()
{
   return {};
}

bool NvapiReflex::WatchOtherSleeps()
{
   return false;
}

uint32_t NvapiReflex::GetOtherSleeps()
{
   return 0;
}

void NvapiReflex::ResetFrameGenerationMultiplier() {}

namespace {
// D3D11's queue of one frame, on Windows' software device
void TestD3D11Queue()
{
   using Microsoft::WRL::ComPtr;
   game = {};
   ComPtr<ID3D11Device> device;
   ComPtr<IDXGIDevice1> dxgi_device;
   ComPtr<IDXGIFactory2> factory;
   ComPtr<IDXGISwapChain1> swapchain;
   const DXGI_SWAP_CHAIN_DESC1 desc = {.Width = 64,
      .Height = 64,
      .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
      .SampleDesc = {1, 0},
      .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
      .BufferCount = 2,
      .SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL};
   if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)) || FAILED(device.As(&dxgi_device)) ||
      FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->CreateSwapChainForComposition(device.Get(), &desc, nullptr, &swapchain)))
      return Check(false, "D3D11: a device");
   const auto get_queue = [&] {
      UINT frames = 0;
      dxgi_device->GetMaximumFrameLatency(&frames);
      return frames;
   };
   const auto present = [&](Mode mode) {
      game.mode = mode;
      Effects::LowLatency::BeginPresent(swapchain.Get(), device.Get(), device.Get());
      Effects::LowLatency::FinishPresent(swapchain.Get(), device.Get());
      return get_queue();
   };
   dxgi_device->SetMaximumFrameLatency(4); // The game's
   game.mode = Mode::Off;
   Effects::LowLatency::CreateDeviceObjects(device.Get());
   Check(get_queue() == 4 && present(Mode::Off) == 4, "D3D11: off leaves the game's queue");
   Check(present(Mode::On) == 1, "D3D11: on makes it one frame");
   Check(present(Mode::Off) == 4, "D3D11: and off again gives the game's back");
   present(Mode::On);
   dxgi_device->SetMaximumFrameLatency(2);
   Check(present(Mode::On) == 2 && present(Mode::Off) == 2, "D3D11: one that the game sets later stays");
   Effects::LowLatency::ReleaseDeviceObjects(device.Get());
   game.mode = Mode::On;
   dxgi_device->SetMaximumFrameLatency(3);
   Effects::LowLatency::CreateDeviceObjects(device.Get());
   Check(get_queue() == 1, "D3D11: on from the device's start");
   Effects::LowLatency::ReleaseDeviceObjects(device.Get());
}
} // namespace

// LowLatency.cpp's, of which the tests only need the setting and frame generation's part
namespace Luma {
namespace Settings {
bool Register(std::span<const Setting>, Kind)
{
   return true;
}

const Setting* Find(std::string_view)
{
   return nullptr;
}

std::optional<Value> GetValue(std::string_view key)
{
   if (key == Effects::LowLatency::Keys::MODE.key)
      return int32_t(game.mode);
   return std::nullopt;
}
} // namespace Settings

bool Game::Registry::HasSupportedApi(ApiSet)
{
   return true;
}

bool Compatibility::HasNativeFg()
{
   return false;
}

const void* Hooks::DeviceProxy::GetDeviceKey(Luma::Device device)
{
   ID3D11Device* const* const d3d11 = std::get_if<ID3D11Device*>(&device);
   return d3d11 ? *d3d11 : nullptr;
}

IUnknown* Hooks::DeviceProxy::Unwrap(IUnknown* object)
{
   return object;
}

Hooks::Scope::Guard::Guard() {}

Hooks::Scope::Guard::~Guard() {}

bool Display::D3D11::D3D12SwapchainProxy::IsProxied(IDXGISwapChain*)
{
   return false;
}

IDXGISwapChain* Display::D3D11::D3D12SwapchainProxy::GetFrameGenerationSwapchain(IDXGISwapChain*)
{
   return nullptr;
}

std::shared_ptr<Hooks::Vulkan::InstanceDispatch> Hooks::Vulkan::FindInstance(const void*)
{
   return nullptr;
}

void Log::Write(Level, std::string_view) {}

void Trace::RegisterValue(std::string_view, double (*)()) {}

namespace Effects {
namespace FG {
bool IsNeeded()
{
   return false;
}

RuntimeInfo GetRuntimeInfo()
{
   RuntimeInfo info;
   info.active_provider = Type::DlssG;
   if (game.provider_swapchain != 0)
      info.active_low_latency = LowLatencyType::Reflex;
   return info;
}

bool ShouldGenerate()
{
   return game.generates;
}

Provider GetProvider()
{
   return Provider::Auto;
}

bool MatchesSelection(Type, Provider)
{
   return true;
}

bool D3D12::OwnsLatency(IDXGISwapChain*)
{
   return false;
}

std::optional<Type> D3D12::GetSwapchainType(IDXGISwapChain*)
{
   return std::nullopt;
}

bool FG::Vulkan::OwnsSwapchain(const Hooks::Vulkan::DeviceDispatch&, VkSwapchainKHR swapchain)
{
   return game.provider_swapchain != 0 && (uint64_t)swapchain == game.provider_swapchain;
}

bool FG::Vulkan::PresentsInD3D12(const Hooks::Vulkan::DeviceDispatch&)
{
   return false;
}

uint64_t FG::Vulkan::StartGameFrame(const Hooks::Vulkan::DeviceDispatch&)
{
   if (!game.provider_swapchain && !game.provider_limits)
      return 0;
   driver.calls += "provider ";
   return ++game.provider_starts;
}

FG::Vulkan::LatencyInfo FG::Vulkan::GetLatencyInfo(const Hooks::Vulkan::DeviceDispatch&)
{
   return {};
}

bool FG::Vulkan::OwnsLatency(const Hooks::Vulkan::DeviceDispatch&)
{
   return game.provider_swapchain != 0;
}
} // namespace FG
} // namespace Effects
} // namespace Luma

int main()
{
   setvbuf(stdout, nullptr, _IONBF, 0); // A crash comes after the last check
   Effects::LowLatency::SetOptions({.enable = true});
   Effects::LowLatency::Register();
   TestReflex();
   TestPacer();
   TestWindows();
   TestGameStart();
   TestD3D11Queue();
   Check(driver.errors.empty(), driver.errors.empty() ? "no invalid use of the driver" : driver.errors.c_str());
   std::printf("%d failed\n", failures);
   return failures;
}
