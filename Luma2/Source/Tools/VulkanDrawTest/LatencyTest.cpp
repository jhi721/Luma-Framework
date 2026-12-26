// Luma's low latency on Vulkan: who lowers the latency of an app that only clears and presents, by gpu, setting, swapchain and Reflex of its own.
// PresentLayer.cpp tells which IDs the presents and the markers have when they reach the driver.
// Usage: LatencyTest.exe nvidia|amd latency|latencygame|latencyids <the module's vulkan-1.dll>. In "latencygame" the app has its own Reflex, in "latencyids" it starts
// late with present IDs of its own. NVIDIA only, both.
// Exit code: the failures.

#include <cstdio>
#include <cstring>
#include <string>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "PresentLayer.hpp"

namespace {
// clang-format off
#define VK_LATENCY_FUNCTIONS(X) \
   X(vkSetLatencySleepModeNV) X(vkLatencySleepNV) X(vkSetLatencyMarkerNV) X(vkWaitSemaphores)
// clang-format on
VK_LATENCY_FUNCTIONS(DECLARE)
} // namespace

int main(int argc, char** argv)
{
   if (argc < 4)
      Fail("usage: nvidia|amd latency|latencygame|latencyids <the module's vulkan-1.dll>", argc);
   const bool amd = strcmp(argv[1], "amd") == 0;
   const bool has_reflex = strcmp(argv[2], "latencygame") == 0;
   const bool has_own_ids = strcmp(argv[2], "latencyids") == 0;
   if (amd && (has_reflex || has_own_ids))
      Fail("only NVIDIA has Reflex", 0);
   SetEnvironmentVariableA("LUMA_TEST_LATENCY", "1"); // The module's option
   const HMODULE luma = LoadLibraryA(argv[3]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   // The name of Luma's current activity, the setting (Effects::LowLatency::Mode) and whether its pacer replaces Reflex
   const auto get_activity = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaLatencyActivity"));
   const auto set_mode = reinterpret_cast<void (*)(int, bool)>(GetProcAddress(luma, "LumaLatencySet"));
   const auto get_latency = reinterpret_cast<double (*)()>(GetProcAddress(luma, "LumaLatencyMs")); // The driver's, by its reports of the last frames
   if (!get_activity || !set_mode || !get_latency)
      Fail("the module isn't this test's", 0);

   CreateInstance("Luma latency test", VK_API_VERSION_1_2, &OnMessage, {"VK_LAYER_LUMA_present", VALIDATION_LAYER});
   const auto get_counts = reinterpret_cast<PresentLayerGetCounts>(GetProcAddress(GetModuleHandleW(L"PresentLayer.dll"), "GetCounts"));
   if (!get_counts)
      Fail("PresentLayer.dll", 0);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan latency test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   VkPhysicalDevicePresentIdFeaturesKHR present_id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .presentId = VK_TRUE};
   VkPhysicalDeviceVulkan12Features features12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &present_id, .timelineSemaphore = VK_TRUE};
   const char* const device_extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PRESENT_ID_EXTENSION_NAME, VK_NV_LOW_LATENCY_2_EXTENSION_NAME};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = has_reflex ? static_cast<const void*>(&features12) : has_own_ids ? &present_id
                                                                                : nullptr,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = has_reflex ? 3u : has_own_ids ? 2u
                                                             : 1u,
      .ppEnabledExtensionNames = device_extensions});
   if (has_reflex)
   {
      VK_LATENCY_FUNCTIONS(LOAD_DEVICE)
   }
   const VkQueue queue = GetQueue(family);

   struct Frame
   {
      VkCommandBuffer commands = VK_NULL_HANDLE;
      VkSemaphore acquired = VK_NULL_HANDLE;
      VkFence done = VK_NULL_HANDLE;
   };

   Frame frames[2];
   const VkCommandPool pool = CreateCommandPool(family);
   for (Frame& frame : frames)
      frame = {.commands = AllocateCommands(pool), .acquired = CreateSemaphoreObject(), .done = CreateFence(VK_FENCE_CREATE_SIGNALED_BIT)};

   // The app's own Reflex
   const VkSemaphoreTypeCreateInfo timeline_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
   const VkSemaphore sleep_end = has_reflex ? CreateSemaphoreObject(&timeline_info) : VK_NULL_HANDLE;
   const auto create_swapchain = [&](uint32_t width, uint32_t height) {
      const VkSwapchainLatencyCreateInfoNV latency = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV, .latencyModeEnable = VK_TRUE};
      swapchain.Create(width, height, has_reflex ? &latency : nullptr);
      if (has_reflex)
      {
         const VkLatencySleepModeInfoNV mode = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, .lowLatencyMode = VK_TRUE};
         Check(vkSetLatencySleepModeNV(device, swapchain.handle, &mode), "vkSetLatencySleepModeNV");
      }
   };
   create_swapchain(160, 90);

   uint64_t frame_id = 0, first_id = has_own_ids ? UINT64_MAX : 0; // The app's IDs start after it
   const auto present = [&](int count) {
      for (int i = 0; i < count; i++)
      {
         PumpMessages();
         const Frame& frame = frames[++frame_id % 2];
         if (has_reflex)
         {
            const VkLatencySleepInfoNV sleep = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, .signalSemaphore = sleep_end, .value = frame_id};
            Check(vkLatencySleepNV(device, swapchain.handle, &sleep), "vkLatencySleepNV");
            const VkSemaphoreWaitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &sleep_end, .pValues = &frame_id};
            Check(vkWaitSemaphores(device, &wait, 1'000'000'000), "vkWaitSemaphores");
            const VkSetLatencyMarkerInfoNV marker = {.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, .presentID = frame_id, .marker = VK_LATENCY_MARKER_SIMULATION_START_NV};
            vkSetLatencyMarkerNV(device, swapchain.handle, &marker);
         }
         WaitAndReset(frame.done);
         const uint32_t image = swapchain.Acquire(frame.acquired);
         Begin(frame.commands);
         ClearForPresent(frame.commands, swapchain.images[image]);
         End(frame.commands);
         Submit(queue, frame.commands, frame.acquired, swapchain.rendered[image], frame.done);
         const uint64_t id = frame_id - first_id;
         const VkPresentIdKHR ids = {.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &id};
         Present(queue, swapchain.handle, image, swapchain.rendered[image], has_reflex || (has_own_ids && frame_id > first_id) ? &ids : nullptr);
      }
   };
   const auto expect = [&](const std::string& what, const std::string& wanted) {
      const std::string activity = get_activity();
      Report(activity == wanted, what, activity + (activity == wanted ? "" : " instead of " + wanted));
   };

   // Of the next presents
   const auto expect_ids = [&](const std::string& what, bool by_luma) {
      constexpr uint32_t COUNT = 20;
      LayerCounts before, after;
      get_counts(&before);
      present(COUNT);
      get_counts(&after);
      const uint32_t identified = after.identified_presents - before.identified_presents, marked = after.marked_presents - before.marked_presents, markers = after.markers - before.markers;
      // Six markers of Luma's in a frame, one of the app's own
      const bool passed = by_luma ? identified == COUNT && marked == COUNT && markers == COUNT * 6 : identified == (has_reflex ? COUNT : 0) && marked == 0 && markers == (has_reflex ? COUNT : 0);
      Report(passed && (!has_reflex || after.present_id == frame_id), what + (by_luma ? ", each present has its markers' ID" : has_reflex ? ", the presents keep the app's IDs"
                                                                                                                                          : ", no IDs or markers"),
         std::to_string(COUNT) + " presents, " + std::to_string(identified) + " with an ID, " + std::to_string(marked) + " with the marker's, " + std::to_string(markers) + " markers");
   };

   const std::string pacer = "Luma's frame pacer", other = "Reflex of the game or another tool";
   const std::string running = has_reflex ? other : amd ? pacer
                                                        : "Reflex";
   set_mode(1, false);
   present(10);
   if (has_own_ids)
   {
      // Reflex finds the frames without IDs, and the app's count up from 1 whenever they start
      present(120);
      for (const bool started : {false, true})
      {
         const std::string what = started ? "with the app's IDs" : "before the app's IDs";
         expect(what, running);
         LayerCounts before, after;
         get_counts(&before);
         constexpr uint32_t COUNT = 60;
         present(COUNT);
         get_counts(&after);
         const uint32_t identified = after.identified_presents - before.identified_presents, markers = after.markers - before.markers;
         Report(identified == (started ? COUNT : 0) && markers == COUNT * 6 && (!started || after.present_id == COUNT), what + ", those that reach the driver",
            std::to_string(identified) + " of " + std::to_string(COUNT) + " presents have one, the last is " + std::to_string(after.present_id) + ", " + std::to_string(markers) + " markers");
         // Presents taken for frames of long ago would have hundreds
         Report(get_latency() > 0.0 && get_latency() < 100.0, what + ", the driver tells the frames' latency", std::to_string(get_latency()) + " ms");
         first_id = frame_id;
      }
      DestroyDevice(swapchain.handle);
      EndApp();
   }
   if (!has_reflex)
      expect("the first presents", amd ? pacer : "Detecting");
   present(80);
   expect("after the detection", running);
   const bool has_ids = !amd && !has_reflex;
   expect_ids("after the detection", has_ids);
   create_swapchain(192, 90);
   present(30);
   expect("another swapchain", running);
   expect_ids("another swapchain", has_ids);
   set_mode(2, false);
   present(30);
   expect("with Boost", running);
   if (!has_reflex)
   {
      set_mode(0, false);
      present(10);
      expect("off", "Off");
      expect_ids("off", has_ids); // The driver's reports go on, to compare
      set_mode(1, false);
      present(10);
      expect("on again", running);
      set_mode(1, true);
      present(30);
      expect("the pacer in place of Reflex", pacer);
      expect_ids("the pacer in place of Reflex", has_ids);
      create_swapchain(224, 90);
      present(30);
      expect("the pacer with another swapchain", pacer);
      set_mode(1, false);
      present(30);
      expect("the pacer isn't forced anymore", running);
   }

   DestroyDevice(swapchain.handle);
   EndApp();
}
