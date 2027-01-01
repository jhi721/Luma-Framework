// Luma's frame generation on Vulkan, in an app that clears and presents: the module (Main.cpp) gives it depth, motion vectors, an image without the UI
// and the UI. Each step tells what frame generation must do in it; then the app presents until its stdin closes, and does it again on another device.
// It also moves an object behind a UI, and checks the images that reach the driver (PresentLayer.cpp): between two of its own there must be one with
// the object halfway, and nothing else may change. Then again with a jittered camera, and with another window's swapchain in each present.
// Usage: FrameGenerationTest.exe nvidia|amd generates|idle <the module's vulkan-1.dll> [once|exclusive|ui|fsr|xess|xesslost|colors|measure|stall|compute|transfer|d3d11|d3d11dlss|bridgefsr|bridgedlss|bridgestarts|bridgefails] [the app's own device extensions]
// "once": only the first device. "fsr": the provider is FSR, which generates on each of the devices. "compute": it presents on a queue without graphics. "transfer": on one without compute either. "d3d11": the app also has a D3D11 device until its end. "d3d11dlss": and Luma's DLSS runs on it, before and after each Vulkan device ends.
// "xess": the provider is XeSS-FG, as "fsr", whose images are DXGI's (DxgiCapture.hpp). "xesslost": and its D3D12 presents fail. "colors": only writes
// what the display gets of the scene, for Check.py to compare a provider's swapchain with the driver's.
// "measure": only prints the GPU's time per frame, its memory and the latency, in the size of LUMA_TEST_SIZE ("2560x1440"), with frames that take the GPU
// LUMA_TEST_LOAD_MS and the CPU LUMA_TEST_BUSY_MS, and tearing with LUMA_TEST_IMMEDIATE. LUMA_TEST_FILL_MS: what 16 MB take the GPU, for the same
// load in several builds. LUMA_TEST_MEASURE: "on" or "off", only with or without generated frames.
// In all the modes, LUMA_TEST_SUBMITS: a frame's submissions. The last one writes the inputs and draws the image, and the load is in those before it.
// LUMA_TEST_TAIL, 0 to 1: the share of the load that comes after the inputs instead, as a game's post-processing. LUMA_TEST_SPREAD=1: the CPU's busy
// time is spread over the submissions, not all before the first one.
// "exclusive": with VK_EXT_full_screen_exclusive, asked for by some of its swapchains and not by others.
// "ui": DLSS-G with and without the alpha of kinds of UI over a scene that moves.
// "stall": a game with uneven frames, for LUMA_TEST_SECONDS: no wait of the provider's may stay without its signal.
// "bridgefsr", "bridgedlss": the provider runs in the 64 bit helper, which takes seconds to start, and which the app ends and suspends. "bridgestarts": only
// that it generates, on the first device. "bridgefails": that it doesn't, and that the app's images are shown.
// "idle": there is no provider for the device, which must present as without Luma's. Exit code: the failures.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Windows.h>
#include <Pdh.h>
#include <PdhMsg.h>
#include <d3d11.h>
#include <tlhelp32.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "FrameGenerationScene.hpp"
#include "CrashReport.hpp"
#include "DxgiCapture.hpp"
#include "OverlayControl.hpp"
#include "PresentLayer.hpp"
#include "TracedFrame.hpp"

namespace {
std::atomic<int> sdk_errors = 0;
std::atomic<int> sleep_races = 0;
std::atomic<size_t> swapchain_images = 0; // Of all the swapchains the app made

// Streamline and NGX do some things wrong with their own images and semaphores, which have names. What they do with another's is Luma's to give them right.
bool IsAboutSdk(std::string_view message)
{
   if (!message.contains("[nv."))
      return false;
   for (size_t image = message.find("VkImage 0x"); image != std::string_view::npos; image = message.find("VkImage 0x", image + 1))
   {
      const std::string_view name = message.substr(std::min(message.size(), message.find_first_not_of("0123456789abcdef", image + 10)));
      if (!name.starts_with("[nv."))
         return false;
   }
   return true;
}

// The modules of the calls on this thread, the last one first
std::string GetCallers()
{
   void* frames[62] = {};
   const USHORT count = CaptureStackBackTrace(1, ARRAYSIZE(frames), frames, nullptr);
   std::string callers, last;
   for (USHORT i = 0; i < count; i++)
   {
      HMODULE module = nullptr;
      char path[MAX_PATH] = "?";
      if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<const char*>(frames[i]), &module))
         GetModuleFileNameA(module, path, MAX_PATH);
      const std::string name = std::string(path).substr(std::string_view(path).find_last_of('\\') + 1);
      if (name != last)
         callers += (callers.empty() ? "" : " < ") + name;
      last = name;
   }
   return callers;
}

// A known issue of Streamline 2.14.16. Vulkan wants a swapchain's present and acquire alone with it. DLSS-G does both on a thread of its own, at a
// time no caller can know, and its guide has the app call slReflexSleep in each frame: only Streamline can keep its vkLatencySleepNV apart from
// them. The same goes for vkGetLatencyTimingsNV in slReflexGetState, which Development builds ask for the latency. Luma's own calls, without Streamline
// among the callers, stay errors.
bool IsSleepRace(const VkDebugUtilsMessengerCallbackDataEXT& data, const std::string& callers)
{
   const std::string_view id = data.pMessageIdName ? data.pMessageIdName : "", message = data.pMessage;
   // By which of the two threads the other's call was found
   const bool sleeps = id == "UNASSIGNED-Threading-MultipleThreads-Read" && (message.starts_with("vkLatencySleepNV()") || message.starts_with("vkGetLatencyTimingsNV()"));
   const bool pacer_calls = id == "UNASSIGNED-Threading-MultipleThreads-Write" && (message.starts_with("vkQueuePresentKHR()") || message.starts_with("vkAcquireNextImageKHR()"));
   const bool presents = message.contains("\"nv.sl.dlss_g.thread.pacer\" (vkQueuePresentKHR)") || message.contains("\"nv.sl.dlss_g.thread.pacer\" (vkAcquireNextImageKHR)");
   return (sleeps || pacer_calls) && message.contains("object of type VkSwapchainKHR") && (message.contains("(vkLatencySleepNV)") || message.contains("(vkGetLatencyTimingsNV)")) &&
      presents && callers.contains("sl.");
}

// A known issue of AMD's library 4.0.2.4555: it makes some semaphores of each swapchain twice, one per image. Nothing else may be left, and no
// more of them however many frames were presented.
bool IsFsrLeak(const VkDebugUtilsMessengerCallbackDataEXT& data)
{
   const std::string_view message = data.pMessage;
   if (!data.pMessageIdName || strcmp(data.pMessageIdName, "VUID-vkDestroyDevice-device-05137") != 0)
      return false;
   size_t leaked = 0, known = 0;
   for (size_t at = message.find(" leaked objects"); at != std::string_view::npos && at > 0 && isdigit(message[at - 1]); at--)
      leaked = strtoull(message.data() + at - 1, nullptr, 10);
   for (size_t at = 0; (at = message.find("[AMD FSR FrameRenderedSemaphore ", at)) != std::string_view::npos; at++)
      known++;
   return leaked != 0 && known == leaked && leaked <= swapchain_images;
}

// Another, in calls of its own
bool IsAboutFsr(const VkDebugUtilsMessengerCallbackDataEXT& data, const std::string& callers)
{
   constexpr std::pair<std::string_view, std::string_view> KNOWN[] = {
      // Three components for an image of four: the generated image's alpha is undefined, which nothing shows
      {"VUID-vkCmdDispatch-OpImageWrite-08795", "variable \"rw_output\""},
   };
   const std::string_view id = data.pMessageIdName ? data.pMessageIdName : "", message = data.pMessage;
   return (callers.contains("VkLayer_khronos_validation.dll < amd_fidelityfx_framegeneration_vk.dll") ||
             callers.contains("VkLayer_khronos_validation.dll < vulkan-1.dll < amd_fidelityfx_framegeneration_vk.dll")) &&
      std::ranges::any_of(KNOWN, [&](const auto& known) { return id == known.first && message.contains(known.second); });
}

VkBool32 VKAPI_CALL OnFrameGenerationMessage(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   if (IsAboutSdk(data->pMessage))
   {
      ++sdk_errors;
      return VK_FALSE;
   }
   std::string callers = GetCallers();
   // It passes some of the libraries' calls on
   if (const size_t layer = callers.find("PresentLayer.dll < "); layer != std::string::npos)
      callers.erase(layer, strlen("PresentLayer.dll < "));
   if (IsFsrLeak(*data) || IsAboutFsr(*data, callers))
   {
      ++sdk_errors;
      return VK_FALSE;
   }
   if (IsSleepRace(*data, callers))
   {
      if (++sleep_races == 1)
         printf("  Streamline's own race: %.900s\n    called by %s\n", data->pMessage, callers.c_str());
      return VK_FALSE;
   }
   // On the library's own thread, with work of the library's on the GPU: ending the app in the middle of it is a driver error by itself. The app
   // fails at its end, and the call waits for the GPU before it goes on.
   if (callers.contains("VkLayer_khronos_validation.dll < amd_fidelityfx_framegeneration_vk.dll < KERNEL32.DLL"))
   {
      PrintValidationError(*data, data->pMessage, callers.c_str());
      Sleep(100);
      return VK_FALSE;
   }
   ReportValidationError(*data, data->pMessage, callers.c_str());
   return VK_FALSE;
}

// From the environment
double GetNumber(const char* name, double without, double smallest, double largest)
{
   char text[16] = "";
   const double number = GetEnvironmentVariableA(name, text, sizeof(text)) != 0 ? atof(text) : without;
   if (number < smallest || number > largest)
      Fail(name, (long long)(number));
   return number;
}

HMODULE luma = nullptr; // The module's vulkan-1.dll
DECLARE(vkCmdWriteTimestamp)

// What the instance gives for all of its devices. The driver's would take the provider's object for a swapchain: the app ends before such a call.
template <typename Function>
void LoadOfInstance(Function& function, const char* name)
{
   function = reinterpret_cast<Function>(vkGetInstanceProcAddr(instance, name));
   HMODULE module = nullptr;
   GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<const char*>(function), &module);
   Report(module == luma, std::string("vkGetInstanceProcAddr's ") + name, module == luma ? "Luma's" : "isn't Luma's");
   if (module != luma)
      Fail(name, 0);
}

struct App
{
   VkSurfaceKHR surface = VK_NULL_HANDLE;
   HWND window = nullptr;
   uint32_t family = 0;
   uint32_t present_family = 0;
   VkSurfaceKHR other_surface = VK_NULL_HANDLE; // Of another window. Null: the app has one.
   std::vector<const char*> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   VkFormat format = VK_FORMAT_B8G8R8A8_UNORM; // Of its swapchains
   const void* swapchain_chain = nullptr; // Of its swapchains, as the format
   uint32_t image_count = 0; // That it asks for and can't do with more, as DOOM (2016). 0: the test's usual one.
   bool uses_instance_functions = false; // vkGetInstanceProcAddr's instead of the device's own
};

constexpr VkExtent2D OTHER_EXTENT = {320, 180};

struct Frame
{
   VkCommandBuffer commands = VK_NULL_HANDLE;
   VkSemaphore acquired = VK_NULL_HANDLE;
   VkSemaphore other_acquired = VK_NULL_HANDLE;
   VkFence done = VK_NULL_HANDLE;
   Buffer scene; // Its texels, once it's drawn
   std::vector<VkCommandBuffer> early; // Submitted before `commands`, with LUMA_TEST_SUBMITS
   uint32_t first_query = 0; // Two of each submission
   bool is_timed = false; // They are written
};

// When the GPU had a submission of the app's, in ms
struct SubmissionTime
{
   uint64_t frame_id = 0;
   double begin = 0.0, end = 0.0;
};

// What a present shows instead of a flat color
struct SceneFrame
{
   Scene::Frame frame;
   void (*set)(VkBuffer, Scene::Jitter) = nullptr; // The module's
};

// A device and what the app has on it
class Presenter
{
public:
   explicit Presenter(const App& app) : app(app)
   {
      const VkDeviceQueueCreateInfo queue_infos[] = {GetQueueInfo(app.family), GetQueueInfo(app.present_family)};
      submits = uint32_t(GetNumber("LUMA_TEST_SUBMITS", 1.0, 1.0, 64.0));
      tail = GetNumber("LUMA_TEST_TAIL", 0.0, 0.0, 1.0);
      spreads_busy = GetNumber("LUMA_TEST_SPREAD", 0.0, 0.0, 1.0) != 0.0;
      CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
         .queueCreateInfoCount = app.present_family == app.family ? 1u : 2u,
         .pQueueCreateInfos = queue_infos,
         .enabledExtensionCount = uint32_t(app.extensions.size()),
         .ppEnabledExtensionNames = app.extensions.data()});
      LOAD_DEVICE(vkCmdWriteTimestamp)
      if (app.uses_instance_functions)
      {
         LoadOfInstance(vkAcquireNextImageKHR, "vkAcquireNextImageKHR");
         LoadOfInstance(vkDeviceWaitIdle, "vkDeviceWaitIdle");
      }
      queue = GetQueue(app.family);
      present_queue = GetQueue(app.present_family);
      const VkCommandPool pool = CreateCommandPool(app.family);
      for (Frame* const frame : {&frames[0], &frames[1], &other_frames[0], &other_frames[1]})
         *frame = {AllocateCommands(pool), CreateSemaphoreObject(), CreateSemaphoreObject(), CreateFence(VK_FENCE_CREATE_SIGNALED_BIT)};
      for (Frame& frame : frames)
      {
         while (frame.early.size() + 1 < submits)
            frame.early.push_back(AllocateCommands(pool));
      }
      frames[1].first_query = 2 * submits;
      pipeline = CreateComputePipeline(CreatePipelineLayout({}), LoadShader("EmptyCS"), "EmptyCS");
   }

   ~Presenter()
   {
      DestroySwapchain();
      DestroyOther();
      DestroyDevice();
   }

   Presenter(const Presenter&) = delete;
   Presenter& operator=(const Presenter&) = delete;

   void DestroySwapchain()
   {
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      vkDestroySwapchainKHR(device, std::exchange(swapchain, VK_NULL_HANDLE), nullptr);
   }

   // From the old one if it's still there. Without `idles` only the app's own work is done then, not the presents.
   void CreateSwapchain(uint32_t width, uint32_t height, bool idles = true)
   {
      SetWindowPos(app.window, nullptr, 0, 0, int(width), int(height), SWP_NOZORDER);
      if (idles)
         Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      else
      {
         WaitForFrames();
         rendered.clear(); // Presents may still wait for them
      }
      const uint32_t families[] = {app.family, app.present_family};
      wanted = {width, height};
      VkSwapchainCreateInfoKHR info = GetSwapchainInfo(app.surface, width, height, app.format);
      if (app.present_family != app.family)
      {
         info.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
         info.queueFamilyIndexCount = 2;
         info.pQueueFamilyIndices = families;
      }
      if (app.image_count != 0)
         info.minImageCount = app.image_count;
      if (GetEnvironmentVariableW(L"LUMA_TEST_IMMEDIATE", nullptr, 0) != 0) // Not for the driver's swapchain, see GetSwapchainInfo
         info.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
      info.pNext = app.swapchain_chain;
      info.oldSwapchain = swapchain;
      const VkSwapchainKHR old = std::exchange(swapchain, ::CreateSwapchain(info));
      vkDestroySwapchainKHR(device, old, nullptr);
      images = GetSwapchainImages(swapchain);
      if (app.image_count != 0)
         Report(images.size() == app.image_count, "as many images as the app asked for", std::to_string(images.size()) + " for " + std::to_string(app.image_count));
      swapchain_images += images.size();
      extent = {width, height};
      while (rendered.size() < images.size())
         rendered.push_back(CreateSemaphoreObject());
   }

   // The other window's, which each present shows too from then on. `apart`: with a present of its own, between the work of the first window's and its
   // present, as a thread of its own can.
   void CreateOther(bool apart = false)
   {
      other = ::CreateSwapchain(GetSwapchainInfo(app.other_surface, OTHER_EXTENT.width, OTHER_EXTENT.height));
      other_images = GetSwapchainImages(other);
      swapchain_images += other_images.size();
      other_apart = moves_overlay = apart;
      while (other_rendered.size() < other_images.size())
         other_rendered.push_back(CreateSemaphoreObject());
   }

   void DestroyOther()
   {
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      vkDestroySwapchainKHR(device, std::exchange(other, VK_NULL_HANDLE), nullptr);
   }

   // With a function of the instance's. The app has no use for the extension: the module turns it on.
   void SetHdrMetadata()
   {
      PFN_vkSetHdrMetadataEXT function = nullptr;
      LoadOfInstance(function, "vkSetHdrMetadataEXT");
      const VkHdrMetadataEXT metadata = {.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT, .maxLuminance = 1000.f};
      function(device, 1, &swapchain, &metadata);
   }

   // As DOOM Eternal, before its first present of a swapchain, and given back. Whether both succeed.
   bool AcquireExclusive() const
   {
      const auto acquire = reinterpret_cast<PFN_vkAcquireFullScreenExclusiveModeEXT>(GetDeviceFunction("vkAcquireFullScreenExclusiveModeEXT"));
      const auto release = reinterpret_cast<PFN_vkReleaseFullScreenExclusiveModeEXT>(GetDeviceFunction("vkReleaseFullScreenExclusiveModeEXT"));
      return acquire(device, swapchain) == VK_SUCCESS && release(device, swapchain) == VK_SUCCESS;
   }

   uint32_t GetWidth() const { return extent.width; }

   void WaitForFrames()
   {
      for (const Frame& frame : frames)
         Wait(frame.done);
   }

   // The next frames' submissions are timed, or no longer
   void SetTiming(bool on)
   {
      const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 4 * submits};
      if (on && !queries)
         queries = CREATE(QueryPool, info);
      is_timing = on;
   }

   // Whether a call tells it within a few frames. Only the device's end can come after.
   bool IsToldLost()
   {
      expects_loss = true;
      for (int i = 0; i < 30 && expects_loss; i++)
         Present();
      return !expects_loss;
   }

   void WaitIdle() const { Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle"); }

   // As a user does: the app goes on until a present tells it, or else until it sees the window's size itself. A driver may scale the images and tell
   // nothing. How it was told.
   std::string Resize(uint32_t width, uint32_t height)
   {
      constexpr uint32_t FRAMES = 30; // The library's thread presents after the app
      SetWindowPos(app.window, nullptr, 0, 0, int(width), int(height), SWP_NOZORDER);
      wanted = {width, height};
      replacements = 1;
      results = {};
      for (uint32_t i = 0; i < FRAMES && replacements != 0; i++)
         Present();
      if (std::exchange(replacements, 0) == 0)
         return results.out_of_date ? "out of date" : "suboptimal";
      VkSurfaceCapabilitiesKHR capabilities = {};
      Check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, app.surface, &capabilities), "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
      const bool sees = capabilities.currentExtent.width == width && capabilities.currentExtent.height == height;
      if (sees)
         CreateSwapchain(width, height);
      return sees ? "" : "not even by the surface, which is still " + std::to_string(capabilities.currentExtent.width) + " wide";
   }

   void Present(const SceneFrame* scene = nullptr)
   {
      PumpMessages();
      Frame& frame = frames[++frame_id % 2];
      const int64_t start = GetMicroseconds();
      WaitAndReset(frame.done);
      const int64_t waited = GetMicroseconds();
      if (std::exchange(frame.is_timed, is_timing))
         ReadTimes(frame);
      uint32_t image = 0;
      const VkResult acquired = vkAcquireNextImageKHR(device, swapchain, 5'000'000'000, frame.acquired, VK_NULL_HANDLE, &image);
      blocked.fence_us += waited - start;
      blocked.acquire_us += GetMicroseconds() - waited;
      if (acquired == VK_ERROR_DEVICE_LOST && std::exchange(expects_loss, false))
         return;
      Check(acquired, "vkAcquireNextImageKHR");
      uint32_t other_image = 0;
      const bool with_other = other && !other_apart;
      if (with_other)
         Check(vkAcquireNextImageKHR(device, other, 5'000'000'000, frame.other_acquired, VK_NULL_HANDLE, &other_image), "vkAcquireNextImageKHR");
      if (scene)
      {
         const size_t texels = size_t(extent.width) * extent.height * size_t(Scene::Input::Count);
         if (!frame.scene.buffer)
            frame.scene = CreateBuffer(texels * sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
         Scene::Fill({reinterpret_cast<uint32_t*>(frame.scene.data), texels}, extent.width, extent.height, scene->frame);
         scene->set(frame.scene.buffer, scene->frame.jitter);
      }
      const uint32_t early = uint32_t(frame.early.size()), tail_fills = uint32_t(std::lround(load.fills * tail)), head_fills = load.fills - tail_fills;
      const auto wait_for_fills = [](VkCommandBuffer commands) {
         constexpr VkMemoryBarrier BARRIER = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
         vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &BARRIER, 0, nullptr, 0, nullptr);
      };
      for (uint32_t i = 0; i < early; i++)
      {
         BeginSubmission(frame, frame.early[i], i);
         wait_for_fills(frame.early[i]);
         Fill(frame.early[i], std::max(head_fills * (i + 1) / early - head_fills * i / early, 1u)); // None is empty
         EndSubmission(frame, frame.early[i], i);
      }
      BeginSubmission(frame, frame.commands, early);
      if (early == 0)
         Fill(frame.commands, head_fills);
      // Where the module writes and tags its images
      vkCmdBindPipeline(frame.commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdDispatch(frame.commands, 1, 1, 1);
      if (tail_fills != 0)
      {
         wait_for_fills(frame.commands);
         Fill(frame.commands, tail_fills);
      }
      const VkClearColorValue COLOR = {.float32 = {float(red) / 255.f, 0.5f, 0.75f, 1.f}};
      if (scene)
      {
         scene->set(VK_NULL_HANDLE, {});
         Transition(frame.commands, images[image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
         const VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {extent.width, extent.height, 1}}; // Input::Color
         vkCmdCopyBufferToImage(frame.commands, frame.scene.buffer, images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
         Transition(frame.commands, images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
      }
      else
         ClearForPresent(frame.commands, images[image], COLOR);
      if (with_other)
         ClearForPresent(frame.commands, other_images[other_image], COLOR);
      EndSubmission(frame, frame.commands, early);
      const VkSemaphore waits[] = {frame.acquired, frame.other_acquired};
      const VkPipelineStageFlags stages[] = {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
      const uint32_t count = with_other ? 2 : 1;
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = count,
         .pWaitSemaphores = waits,
         .pWaitDstStageMask = stages,
         .commandBufferCount = 1,
         .pCommandBuffers = &frame.commands,
         .signalSemaphoreCount = 1,
         .pSignalSemaphores = &rendered[image]};
      if (load.before_submit_ms != 0)
         Sleep(load.before_submit_ms);
      const auto stay_busy = [&] {
         const int64_t time_us = load.busy_ms * 1000 / (spreads_busy ? submits : 1);
         for (const int64_t start = GetMicroseconds(); GetMicroseconds() - start < time_us;) // A Sleep takes up to 16 ms
            YieldProcessor();
      };
      stay_busy();
      // Without a fence or semaphores: the last submission's fence and semaphore wait for all that came before it on the queue
      for (const VkCommandBuffer& commands : frame.early)
      {
         const VkSubmitInfo early_submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
         Check(vkQueueSubmit(queue, 1, &early_submit, VK_NULL_HANDLE), "vkQueueSubmit");
         if (spreads_busy)
            stay_busy();
      }
      Check(vkQueueSubmit(queue, 1, &submit, frame.done), "vkQueueSubmit");
      if (load.before_present_ms != 0)
         Sleep(load.before_present_ms);
      if (other && other_apart)
      {
         PresentOther();
         // Luma's overlay leaves the window for this one, whose present may still wait for what it signaled there
         if (std::exchange(moves_overlay, false))
            Sleep(1100); // VulkanOverlay.cpp's HANDOFF_MS
      }
      const VkSwapchainKHR swapchains[] = {swapchain, other};
      const uint32_t image_indices[] = {image, other_image};
      const VkPresentInfoKHR present_info = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &rendered[image],
         .swapchainCount = count,
         .pSwapchains = swapchains,
         .pImageIndices = image_indices};
      const int64_t presents = GetMicroseconds();
      const VkResult presented = vkQueuePresentKHR(present_queue, &present_info);
      blocked.present_us += GetMicroseconds() - presents;
      results.Add(presented);
      if (presented == VK_ERROR_DEVICE_LOST && std::exchange(expects_loss, false))
         return;
      // Asked of a game once, to leave the provider's swapchain
      if (presented == VK_ERROR_OUT_OF_DATE_KHR && app.present_family != app.family && ++refused_presents == 1)
         return CreateSwapchain(extent.width, extent.height);
      // Or for another output mode
      if ((presented == VK_ERROR_OUT_OF_DATE_KHR || presented == VK_SUBOPTIMAL_KHR) && replacements > 0)
      {
         replacements--;
         if (std::exchange(acquires_again, false) && presented == VK_ERROR_OUT_OF_DATE_KHR)
            next_acquire = AcquireAgain();
         return CreateSwapchain(wanted.width, wanted.height);
      }
      Check(presented, "vkQueuePresentKHR");
   }

   // What a frame costs beside its image
   struct
   {
      uint32_t fills = 0; // Of 16 MB, on the GPU
      uint32_t before_submit_ms = 0, before_present_ms = 0; // On the CPU
      uint32_t busy_ms = 0; // The same, exactly
   } load;

   // How long Present has been in each of its calls
   struct
   {
      int64_t fence_us = 0, acquire_us = 0, present_us = 0;
   } blocked;

   std::vector<SubmissionTime> times; // In the queue's order, of the timed frames that the GPU was done with by a later Present
   uint32_t red = 64; // Of the flat color
   uint32_t replacements = 0; // Presents that may still ask for another swapchain
   ResultCounts results; // Of the app's presents
   bool acquires_again = false; // After the next of these, into:
   VkResult next_acquire = VK_SUCCESS;

private:
   void BeginSubmission(const Frame& frame, VkCommandBuffer commands, uint32_t index) const
   {
      Begin(commands);
      if (!frame.is_timed)
         return;
      if (index == 0)
         vkCmdResetQueryPool(commands, queries, frame.first_query, 2 * submits);
      // Not the top of the pipe, which the GPU gets to while it still works for the submission before
      vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, queries, frame.first_query + 2 * index);
   }

   void EndSubmission(const Frame& frame, VkCommandBuffer commands, uint32_t index) const
   {
      if (frame.is_timed)
         vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries, frame.first_query + 2 * index + 1);
      End(commands);
   }

   // Of the last frame that had these objects
   void ReadTimes(const Frame& frame)
   {
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(physical_device, &properties);
      std::vector<uint64_t> ticks(2 * submits);
      Check(vkGetQueryPoolResults(device, queries, frame.first_query, 2 * submits, ticks.size() * sizeof(uint64_t), ticks.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT), "vkGetQueryPoolResults");
      const auto get_ms = [&](uint64_t tick) { return double(tick) * double(properties.limits.timestampPeriod) / 1e6; };
      for (uint32_t i = 0; i < submits; i++)
         times.push_back({.frame_id = frame_id - std::size(frames), .begin = get_ms(ticks[2 * i]), .end = get_ms(ticks[2 * i + 1])});
   }

   void Fill(VkCommandBuffer commands, uint32_t fills)
   {
      constexpr VkDeviceSize SIZE = 16 << 20;
      if (fills != 0 && !load_buffer)
         load_buffer = CreateLoadBuffer(SIZE);
      for (uint32_t i = 0; i < fills; i++)
         vkCmdFillBuffer(commands, load_buffer, 0, SIZE, i);
   }

   // In the GPU's own memory: over PCIe the fills would leave the GPU to the provider's work, as no game's frame does
   static VkBuffer CreateLoadBuffer(VkDeviceSize size)
   {
      const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
      const VkBuffer buffer = CREATE(Buffer, info);
      VkMemoryRequirements requirements = {};
      vkGetBufferMemoryRequirements(device, buffer, &requirements);
      const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
      Check(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
      return buffer;
   }

   // As a game does that looks only at this result
   VkResult AcquireAgain()
   {
      constexpr VkFenceCreateInfo FENCE = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      VkFence fence = VK_NULL_HANDLE;
      Check(vkCreateFence(device, &FENCE, nullptr, &fence), "vkCreateFence");
      uint32_t image = 0;
      const VkResult result = vkAcquireNextImageKHR(device, swapchain, 1'000'000'000, VK_NULL_HANDLE, fence, &image);
      if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)
         Check(vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000), "vkWaitForFences");
      vkDestroyFence(device, fence, nullptr);
      return result;
   }

   void PresentOther()
   {
      Frame& frame = other_frames[frame_id % 2];
      WaitAndReset(frame.done);
      uint32_t image = 0;
      Check(vkAcquireNextImageKHR(device, other, 5'000'000'000, frame.acquired, VK_NULL_HANDLE, &image), "vkAcquireNextImageKHR");
      Begin(frame.commands);
      ClearForPresent(frame.commands, other_images[image], {.float32 = {0.25f, 0.5f, 0.75f, 1.f}});
      End(frame.commands);
      constexpr VkPipelineStageFlags STAGE = VK_PIPELINE_STAGE_TRANSFER_BIT;
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &frame.acquired,
         .pWaitDstStageMask = &STAGE,
         .commandBufferCount = 1,
         .pCommandBuffers = &frame.commands,
         .signalSemaphoreCount = 1,
         .pSignalSemaphores = &other_rendered[image]};
      Check(vkQueueSubmit(queue, 1, &submit, frame.done), "vkQueueSubmit");
      const VkPresentInfoKHR present_info = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &other_rendered[image],
         .swapchainCount = 1,
         .pSwapchains = &other,
         .pImageIndices = &image};
      Check(vkQueuePresentKHR(present_queue, &present_info), "vkQueuePresentKHR");
   }

   const App& app;
   VkQueue queue = VK_NULL_HANDLE;
   VkQueue present_queue = VK_NULL_HANDLE;
   Frame frames[2];
   Frame other_frames[2]; // Of its own presents
   VkPipeline pipeline = VK_NULL_HANDLE;
   VkBuffer load_buffer = VK_NULL_HANDLE;
   uint32_t submits = 1; // Of a frame
   double tail = 0.0; // The load's share after the inputs
   bool spreads_busy = false;
   VkQueryPool queries = VK_NULL_HANDLE;
   bool is_timing = false;
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   VkExtent2D extent = {};
   VkExtent2D wanted = {}; // The next swapchain's
   std::vector<VkImage> images;
   std::vector<VkSemaphore> rendered; // One per image
   VkSwapchainKHR other = VK_NULL_HANDLE;
   std::vector<VkImage> other_images;
   std::vector<VkSemaphore> other_rendered; // One per image, for its own presents
   bool other_apart = false;
   bool moves_overlay = false; // At the next present
   bool expects_loss = false; // Of the device, by the next calls
   uint64_t frame_id = 0;
   uint32_t refused_presents = 0;
};

using Color = std::array<float, 3>;

// The code values the display gets, in [0, 1]
Color GetTexel(const PresentedImage& image, uint32_t x, uint32_t y)
{
   const uint32_t texel = image.pixels[size_t(y) * image.extent.width + x];
   if (image.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
      return {float(texel & 0x3FF) / 1023.f, float(texel >> 10 & 0x3FF) / 1023.f, float(texel >> 20 & 0x3FF) / 1023.f};
   return {float(texel >> 16 & 0xFF) / 255.f, float(texel >> 8 & 0xFF) / 255.f, float(texel & 0xFF) / 255.f}; // B8G8R8A8_UNORM
}

float GetDifference(const Color& a, const Color& b)
{
   return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])});
}

struct Difference
{
   void Add(float value)
   {
      largest = std::max(largest, value);
      sum += value;
      count++;
   }

   float GetMean() const { return count ? float(sum / count) : 0.f; }

   float largest = 0.f;
   double sum = 0.0;
   uint32_t count = 0;
};

// How far the object has moved, in frames, by the red texels outside the UI's rows
float FindObject(const PresentedImage& image)
{
   double sum = 0.0, count = 0.0;
   for (uint32_t y = Scene::OBJECT_TOP; y < Scene::OBJECT_TOP + Scene::OBJECT_SIZE; y++)
   {
      if (y + 4 >= Scene::UI.top && y < Scene::UI.bottom + 4)
         continue;
      for (uint32_t x = 0; x < image.extent.width; x++)
      {
         const Color color = GetTexel(image, x, y);
         if (color[0] > color[2] + 0.06f)
         {
            sum += x + 0.5;
            count++;
         }
      }
   }
   return count == 0.0 ? -1.f : float((sum / count - Scene::OBJECT_SIZE / 2 - Scene::FIRST_X) / Scene::STEP);
}

// PresentLayer.dll's
struct Layer
{
   PresentLayerCapture capture = nullptr;
   PresentLayerGet get = nullptr;
   PresentLayerCountIdles count_idles = nullptr;
   PresentLayerRefusePass refuse_pass = nullptr;
   PresentLayerRefuseFramebuffer refuse_framebuffer = nullptr;
   PresentLayerHideCompute hide_compute = nullptr;
   PresentLayerTakeResults take_results = nullptr;
   PresentLayerMakeSuboptimal make_suboptimal = nullptr;
   PresentLayerHoldShared hold_shared = nullptr;
   PresentLayerLoseFrames lose_frames = nullptr;
   PresentLayerCountExclusive count_exclusive = nullptr;
};

Layer layer;

// The next presents, of whichever swapchain the window has: the driver's, or a provider's of DXGI
void Capture(uint32_t count, uint32_t width)
{
   DxgiCapture::Capture(count, width);
   layer.capture(count, width);
}

bool GetPresented(uint32_t index, PresentedImage* image)
{
   return DxgiCapture::GetPresented(index, image) || layer.get(index, image);
}

// What the display gets of the scene that doesn't move, as it is: the color space, whether it's 10 bit, and the texels
void WriteColors(Presenter& presenter, void (*set)(VkBuffer, Scene::Jitter), const char* path)
{
   const SceneFrame scene = {.frame = {.object_x = Scene::FIRST_X}, .set = set};
   for (int i = 0; i < 20; i++)
      presenter.Present(&scene);
   Capture(1, presenter.GetWidth());
   PresentedImage image;
   bool shown = false;
   for (int i = 0; i < 20 && !shown; i++)
   {
      presenter.Present(&scene);
      shown = GetPresented(0, &image);
   }
   Report(shown, path, shown ? "written" : "nothing was presented");
   if (!shown)
      return;
   const uint32_t header[] = {uint32_t(image.color_space), image.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32, image.extent.width, image.extent.height};
   std::ofstream file(path, std::ios::binary);
   file.write(reinterpret_cast<const char*>(header), sizeof(header));
   file.write(reinterpret_cast<const char*>(image.pixels), std::streamsize(image.extent.width) * image.extent.height * sizeof(uint32_t));
}

// The object moves by a known distance per frame, and what is presented from then on is what the scene is halfway between two frames, or in one. A
// failure leaves the images next to the app.
void CheckImages(Presenter& presenter, void (*set)(VkBuffer, Scene::Jitter), bool fsr, const std::string& when = "", bool jitters = false, bool xess = false)
{
   constexpr uint32_t STILL_FRAMES = 20, MOVING_FRAMES = 28, FIRST_KEPT = 7, KEPT = 26;
   const int failures_before = failures;
   constexpr Scene::Jitter JITTERS[] = {{-0.375f, 0.125f}, {0.375f, -0.375f}, {-0.125f, 0.375f}, {0.25f, -0.125f}};
   const auto get_jitter = [&](uint32_t frame) { return jitters ? JITTERS[frame % std::size(JITTERS)] : Scene::Jitter{}; };
   for (uint32_t frame = 0; frame < STILL_FRAMES + MOVING_FRAMES; frame++)
   {
      const uint32_t moved = frame < STILL_FRAMES ? 0 : frame - STILL_FRAMES + 1;
      if (moved == FIRST_KEPT)
         Capture(KEPT, presenter.GetWidth());
      const SceneFrame scene = {.frame = {.object_x = Scene::FIRST_X + moved * Scene::STEP, .moves = moved != 0, .jitter = get_jitter(frame)}, .set = set};
      presenter.Present(&scene);
   }
   std::vector<PresentedImage> presented(KEPT);
   for (uint32_t i = 0; i < KEPT; i++)
   {
      if (!GetPresented(i, &presented[i]))
         return Report(false, "the images", "only " + std::to_string(i) + " were presented");
   }

   // The colors as they're presented, by the first of the app's frames that has them
   std::array<Color, Scene::COLORS> palette = {};
   std::array<bool, Scene::COLORS> known = {};
   std::vector<float> positions;
   for (const PresentedImage& image : presented)
      positions.push_back(FindObject(image));
   const auto is_own = [&](float position) { return std::abs(position - std::round(position)) < 0.25f; };
   if (std::ranges::none_of(positions, is_own))
      return Report(false, "the images", "none is the app's");
   for (size_t i = 0; i < presented.size(); i++)
   {
      const uint32_t object_x = Scene::FIRST_X + uint32_t(std::lround(std::max(positions[i], 0.f))) * Scene::STEP;
      for (uint32_t texel = 0; texel < presented[i].extent.width * presented[i].extent.height && is_own(positions[i]); texel++)
      {
         const uint32_t x = texel % presented[i].extent.width, y = texel / presented[i].extent.width, color = Scene::GetColor(x, y, object_x, true);
         if (!std::exchange(known[color], true))
            palette[color] = GetTexel(presented[i], x, y);
      }
   }

   // What the SDKs' guides make of a translucent UI, from the frame after the generated one. DLSS-G blends the presented values, which only equals
   // the app's blend in SDR. FSR finds the UI by the image without it, and leaves its pixels as they are in that frame, with the scene behind them.
   // XeSS-FG does that too where the presented image isn't the UI's texture blended over the one without it by the presented values: in HDR10.
   const bool from_next = fsr || (xess && presented[0].color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT);
   const auto get_translucent = [&](uint32_t x, uint32_t y, uint32_t object_x) {
      const uint32_t next_x = object_x + Scene::STEP / 2;
      const Color &shown = palette[Scene::GetColor(x, y, next_x, true)], &behind = palette[Scene::GetColor(x, y, object_x, false)], &next = palette[Scene::GetColor(x, y, next_x, false)];
      const float through = from_next ? 0.f : 1.f - float(Scene::TRANSLUCENT[0] >> 24) / 255.f;
      Color result;
      for (size_t i = 0; i < result.size(); i++)
         result[i] = shown[i] + through * (behind[i] - next[i]);
      return result;
   };
   uint32_t generated = 0;
   float worst_step = 0.f, worst_place = 0.f;
   Difference app, background;
   float ui = 0.f, translucent = 0.f, translucent_guide = 0.f, guide = 0.f, object = 0.f, stripes = 0.f; // The worst image's means
   for (size_t i = 0; i < presented.size(); i++)
   {
      if (i > 0)
         worst_step = std::max(worst_step, std::abs(positions[i] - positions[i - 1] - 0.5f));
      const PresentedImage& image = presented[i];
      const bool is_generated = !is_own(positions[i]);
      // The nearest place it can be in
      const float place = is_generated ? std::floor(positions[i]) + 0.5f : std::round(positions[i]);
      const uint32_t object_x = Scene::FIRST_X + uint32_t(std::max(place, 0.f) * Scene::STEP);
      const Scene::Rect at = Scene::GetObject(object_x);
      generated += is_generated;
      worst_place = std::max(worst_place, std::abs(positions[i] - place) * Scene::STEP);
      constexpr uint32_t EDGE = 12; // What the object uncovers has to be made up
      const Scene::Rect inside = {at.left + EDGE, at.top + EDGE, at.right - EDGE, at.bottom - EDGE}, around = {at.left - EDGE, at.top - EDGE, at.right + EDGE, at.bottom + EDGE};
      Difference of_ui, of_translucent, of_translucent_guide, of_guide, of_object, of_stripes;
      for (uint32_t y = 0; y < image.extent.height; y++)
      {
         for (uint32_t x = 0; x < image.extent.width; x++)
         {
            const float difference = GetDifference(GetTexel(image, x, y), palette[Scene::GetColor(x, y, object_x, true)]);
            if (!is_generated)
               app.Add(difference);
            else if (Scene::UI.Has(x, y))
               of_ui.Add(difference);
            else if (Scene::TRANSLUCENT_UI.Has(x, y) && (inside.Has(x, y) || !around.Has(x, y)))
            {
               const Color expected = get_translucent(x, y, object_x);
               of_translucent.Add(difference);
               of_translucent_guide.Add(GetDifference(GetTexel(image, x, y), expected));
               of_guide.Add(GetDifference(expected, palette[Scene::GetColor(x, y, object_x, true)]));
            }
            else if (inside.Has(x, y))
               (y < Scene::STRIPES_TOP ? of_object : of_stripes).Add(difference);
            else if (!around.Has(x, y))
               background.Add(difference);
         }
      }
      ui = std::max(ui, of_ui.GetMean());
      translucent = std::max(translucent, of_translucent.GetMean());
      translucent_guide = std::max(translucent_guide, of_translucent_guide.GetMean());
      guide = std::max(guide, of_guide.GetMean());
      object = std::max(object, of_object.GetMean());
      stripes = std::max(stripes, of_stripes.GetMean());
   }
   const auto report = [&](bool passed, const char* what, const char* format, auto... values) {
      char detail[128];
      snprintf(detail, sizeof(detail), format, values...);
      Report(passed, what + when, detail);
   };
   report(app.largest < 0.003f, "the app's own images", "%.4f off", app.largest);
   report(generated == KEPT / 2 && worst_step < 0.25f && worst_place < 3.f, "one image between two of the app's", "%u of %u, the steps %.2f of half a frame's move off, the object %.1f pixels off the middle", generated, KEPT, worst_step * 2.f, worst_place);
   if (worst_step >= 0.25f)
   {
      printf("  the object's places, in the app's frames:");
      for (const float position : positions)
         printf(" %.2f", position);
      printf("\n");
   }
   // DLSS-G itself draws the stripes' edges softer from vectors of half the size: 0.0038 through Streamline too
   const float sharp = !fsr && Scene::GetRenderDivisor() > 1 ? 0.005f : 0.003f;
   float object_limit = sharp, stripes_limit = sharp, translucent_limit = 0.003f;
   // XeSS-FG's first images after the object starts to move are further off in SDR, and more on AMD or from depth and vectors of half the size (the
   // runs in HDR10, on a surface without it). On D3D12 without Luma the same frames have the same values, of the object, its stripes and the
   // translucent UI: 0.0058, 0.0109, 0.0025 on NVIDIA, 0.0078, 0.0116, 0.0030 on AMD, up to 0.0139, 0.0122, 0.0062 from half the size on both.
   // Vectors of a wrong scale make it 0.024, 0.018, 0.0096.
   if (xess && presented[0].color_space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
   {
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(physical_device, &properties);
      const bool half = Scene::GetRenderDivisor() > 1, amd = properties.vendorID == 0x1002;
      stripes_limit = 0.013f;
      if (half)
         object_limit = 0.015f, translucent_limit = 0.007f;
      else if (amd)
         object_limit = 0.0085f, translucent_limit = 0.0035f;
      else
         object_limit = 0.007f;
   }
   report(object < object_limit && stripes < stripes_limit, "the object in them", "%.4f off, its stripes %.4f", object, stripes);
   report(ui < 0.003f, "the UI in them", "%.4f off", ui);
   report(from_next ? translucent_guide < 0.003f : translucent < std::max(translucent_limit, guide), "the translucent UI in them", "%.4f off, %.4f by the SDK's guide, %.4f between the two", translucent, guide, translucent_guide);
   report(background.largest < 0.03f, "the background in them", "%.4f off", background.largest);
   // PQ's of 203 nits, the paper white of the run. Luma presents SDR where the surface has no HDR10.
   const float white = presented[0].color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT ? 0.5806f : 1.f;
   Report(GetDifference(palette[Scene::WHITE_INDEX], {white, white, white}) < 0.004f && GetDifference(palette[Scene::BLACK_INDEX], {}) < 0.002f, "the levels of white and black" + when,
      std::to_string(palette[Scene::WHITE_INDEX][1]) + ", " + std::to_string(palette[Scene::BLACK_INDEX][1]));
   for (size_t i = 0; i < presented.size() && failures != failures_before; i++)
   {
      std::ofstream file("presented_" + std::to_string(i) + ".ppm", std::ios::binary);
      file << "P6 " << presented[i].extent.width << " " << presented[i].extent.height << " 255\n";
      for (uint32_t texel = 0; texel < presented[i].extent.width * presented[i].extent.height; texel++)
      {
         for (const float channel : GetTexel(presented[i], texel % presented[i].extent.width, texel / presented[i].extent.width))
            file.put(char(std::lround(channel * 255.f)));
      }
   }
}

// Of Scene::UI_INPUT_HUDLESS..., as the state has them
std::string GetInputNames(uint32_t inputs)
{
   return std::string(inputs & Scene::UI_INPUT_HUDLESS ? " with hudless" : "") + (inputs & (Scene::UI_INPUT_COLOR | Scene::UI_INPUT_ALPHA) ? " and ui" : "");
}

// How far DLSS-G's images are from what the app would have drawn halfway, in 255ths of the range
struct LayersResult
{
   struct Area
   {
      const char* name;
      double mean = 0.0; // Of all of them
      double worst_mean = 0.0; // The worst image's
      double worst_share = 0.0; // The largest share of an image's texels that are over 10 of 255 off
   };

   std::vector<Area> areas; // LAYERS, what is within 8 texels of them, and the rest of the scene
   uint32_t generated = 0;
   uint32_t unknown = 0; // Texels whose color none of the app's own images has
};

// Scene::LAYERS over a background that moves, while the object moves too. Every texel's color is known from the app's own images of the same move.
LayersResult MeasureLayers(Presenter& presenter, void (*set)(VkBuffer, Scene::Jitter), Scene::Alpha alpha, bool hdr, const std::string& path)
{
   constexpr uint32_t STILL_FRAMES = 20, MOVING_FRAMES = 28, FIRST_KEPT = 7, KEPT = 26;
   const auto get_frame = [&](uint32_t object_x, bool moves) { return Scene::Frame{.object_x = object_x, .moves = moves, .layers = true, .blends_linear = hdr, .alpha = alpha}; };
   for (uint32_t frame = 0; frame < STILL_FRAMES + MOVING_FRAMES; frame++)
   {
      const uint32_t moved = frame < STILL_FRAMES ? 0 : frame - STILL_FRAMES + 1;
      if (moved == FIRST_KEPT)
         Capture(KEPT, presenter.GetWidth());
      const SceneFrame scene = {.frame = get_frame(Scene::FIRST_X + moved * Scene::STEP, moved != 0), .set = set};
      presenter.Present(&scene);
   }

   struct Shown
   {
      PresentedImage image;
      bool is_own = false;
      uint32_t object_x = 0;
      std::vector<uint32_t> color; // As the app would draw it
   };

   std::vector<Shown> all;
   for (PresentedImage image; all.size() < KEPT && GetPresented(uint32_t(all.size()), &image);)
   {
      const float position = std::max(FindObject(image), 0.f);
      Shown shown = {.image = image, .is_own = std::abs(position - std::round(position)) < 0.25f};
      shown.object_x = Scene::FIRST_X + uint32_t((shown.is_own ? std::round(position) : std::floor(position) + 0.5f) * Scene::STEP);
      const size_t size = size_t(image.extent.width) * image.extent.height;
      shown.color.resize(size * size_t(Scene::Input::Count));
      Scene::Fill(shown.color, image.extent.width, image.extent.height, get_frame(shown.object_x, true));
      shown.color.resize(size);
      all.push_back(std::move(shown));
   }
   std::unordered_map<uint32_t, Color> palette;
   for (const Shown& shown : all)
   {
      for (uint32_t i = 0; i < shown.color.size() && shown.is_own; i++)
         palette.try_emplace(shown.color[i], GetTexel(shown.image, i % shown.image.extent.width, i / shown.image.extent.width));
   }
   LayersResult result;
   for (const Scene::Layer& layer : Scene::LAYERS)
      result.areas.push_back({layer.name});
   result.areas.push_back({"around them"});
   result.areas.push_back({"the rest"});
   const auto find_area = [](uint32_t x, uint32_t y, uint32_t margin) {
      return size_t(std::ranges::find_if(Scene::LAYERS, [&](const Scene::Layer& layer) { return Scene::Rect{layer.rect.left - margin, layer.rect.top - margin, layer.rect.right + margin, layer.rect.bottom + margin}.Has(x, y); }) - Scene::LAYERS.begin());
   };
   double worst = -1.0;
   for (const Shown& shown : all)
   {
      if (shown.is_own)
         continue;
      result.generated++;
      const auto [width, height] = shown.image.extent;
      const Scene::Rect at = Scene::GetObject(shown.object_x);
      constexpr uint32_t EDGE = 12, BORDER = 24; // What the object uncovers, and what comes into the image, has to be made up
      const Scene::Rect inside = {at.left + EDGE, at.top + EDGE, at.right - EDGE, at.bottom - EDGE}, around = {at.left - EDGE, at.top - EDGE, at.right + EDGE, at.bottom + EDGE};
      std::vector<Difference> differences(result.areas.size());
      std::vector<uint32_t> off(result.areas.size());
      for (uint32_t y = BORDER; y < height - BORDER; y++)
      {
         for (uint32_t x = BORDER; x < width - BORDER; x++)
         {
            if (around.Has(x, y) && !inside.Has(x, y))
               continue;
            size_t area = find_area(x, y, 0);
            if (area == Scene::LAYERS.size() && find_area(x, y, 8) == Scene::LAYERS.size())
               area++;
            const auto wanted = palette.find(shown.color[size_t(y) * width + x]);
            if (wanted == palette.end())
            {
               result.unknown++;
               continue;
            }
            const float difference = 255.f * GetDifference(GetTexel(shown.image, x, y), wanted->second);
            differences[area].Add(difference);
            off[area] += difference > 10.f;
         }
      }
      double sum = 0.0;
      for (size_t i = 0; i < differences.size(); i++)
      {
         LayersResult::Area& area = result.areas[i];
         area.mean += differences[i].GetMean();
         area.worst_mean = std::max(area.worst_mean, double(differences[i].GetMean()));
         area.worst_share = std::max(area.worst_share, double(off[i]) / std::max(differences[i].count, 1u));
         sum += i < Scene::LAYERS.size() ? differences[i].GetMean() : 0.0;
      }
      if (path.empty() || sum <= worst)
         continue;
      worst = sum;
      std::ofstream file(path, std::ios::binary);
      file << "P6 " << width << " " << height << " 255\n";
      for (uint32_t i = 0; i < width * height; i++)
      {
         for (const float channel : GetTexel(shown.image, i % width, i / width))
            file.put(char(std::lround(channel * 255.f)));
      }
   }
   for (LayersResult::Area& area : result.areas)
      area.mean /= std::max(result.generated, 1u);
   return result;
}

// What DLSS-G makes of the UI with the image without it alone, and with the UI or its alpha to interpolate it apart, in one start: a game can turn these on
// and off too. With LUMA_TEST_UI_IMAGES it also compares more ways of giving the alpha, and leaves the worst image of each next to the app.
void CheckLayers(Presenter& presenter, void (*set)(VkBuffer, Scene::Jitter), void (*set_inputs)(uint32_t), bool (*set_setting)(const char*, const char*), const char* (*get_state)(), bool hdr)
{
   struct Variant
   {
      const char* name;
      uint32_t inputs;
      bool recomposes = true;
      Scene::Alpha alpha = Scene::Alpha::Own;
      bool always = false;
   };

   constexpr uint32_t HUDLESS = Scene::UI_INPUT_HUDLESS, COLOR = HUDLESS | Scene::UI_INPUT_COLOR, ALPHA = HUDLESS | Scene::UI_INPUT_ALPHA;
   constexpr Variant VARIANTS[] = {{"nothing", 0}, {"no UI", HUDLESS, true, Scene::Alpha::Own, true}, {"its alpha", ALPHA, true, Scene::Alpha::Own, true}, {"alpha again", ALPHA}, {"alpha, setting off", ALPHA, false, Scene::Alpha::Own, true},
      {"alpha as presented", ALPHA, true, Scene::Alpha::Presented}, {"alpha or brightest", ALPHA, true, Scene::Alpha::Brightest}, {"alpha 1", ALPHA, true, Scene::Alpha::Opaque}, {"color and alpha", COLOR}, {"all three", COLOR | ALPHA}, {"no UI again", HUDLESS, true, Scene::Alpha::Own, true}};
   const bool all = GetEnvironmentVariableA("LUMA_TEST_UI_IMAGES", nullptr, 0) != 0;
   std::map<std::string, LayersResult> results;
   for (const Variant& variant : VARIANTS)
   {
      if (!variant.always && !all)
         continue;
      const std::string name = variant.name;
      set_inputs(variant.inputs);
      set_setting("Development.FrameGeneration.DLSS.RecomposeUi", variant.recomposes ? "true" : "false");
      const std::string wanted = "generating 2 frames" + GetInputNames(variant.inputs);
      std::string state;
      for (int i = 0; i < 240 && state != wanted; i++)
      {
         presenter.Present();
         state = i < 8 ? "" : get_state();
      }
      LayersResult result = MeasureLayers(presenter, set, variant.alpha, hdr, all ? "layers_" + name + ".ppm" : "");
      if (results.empty())
      {
         printf("  %-20s", "mean / worst image's share over 10, of 255");
         for (const LayersResult::Area& area : result.areas)
            printf(" %16s", area.name);
         printf("\n");
      }
      printf("  %-42s", variant.name);
      for (const LayersResult::Area& area : result.areas)
         printf("    %5.2f / %4.1f%%", area.mean, 100.0 * area.worst_share);
      printf("\n");
      Report(state == wanted && result.generated == 13 && result.unknown < 100, name, state + ", " + std::to_string(result.generated) + " images, " + std::to_string(result.unknown) + " texels aren't known");
      results[name] = std::move(result);
   }
   set_setting("Development.FrameGeneration.DLSS.RecomposeUi", "true");
   set_inputs(Scene::UI_INPUTS_DEFAULT);
   const auto get_largest_change = [&](const std::string& one, const std::string& other) {
      double largest = 0.0;
      for (size_t i = 0; i < results[one].areas.size(); i++)
         largest = std::max(largest, std::abs(results[one].areas[i].mean - results[other].areas[i].mean));
      return largest;
   };
   const auto report_change = [&](const std::string& one, const std::string& other) {
      const double change = get_largest_change(one, other);
      Report(change < 0.5, one + " and " + other, "the means are at most " + std::to_string(change) + " of 255 apart");
   };
   report_change("no UI", "no UI again");
   if (all)
   {
      report_change("its alpha", "alpha again");
      report_change("its alpha", "color and alpha");
   }
   // What is added to the scene (the last two layers) has no alpha to take it apart by
   const std::vector<LayersResult::Area>&without = results["no UI"].areas, &with = results["its alpha"].areas, &off = results["alpha, setting off"].areas;
   for (size_t i = 0; i < with.size(); i++)
   {
      const bool is_additive = i == 4 || i == 5;
      Report(with[i].mean < without[i].mean * (is_additive ? 1.5 : 0.75), std::string("the alpha's ") + with[i].name, std::to_string(with[i].mean) + " of 255 off, without it " + std::to_string(without[i].mean));
   }
   Report(off[1].mean > with[1].mean * 4.0, "the setting turns it off", std::to_string(off[1].mean) + " of 255 off");
}

// What Windows counts of this process on the GPUs, as the Task Manager shows it
class GpuCounters
{
public:
   GpuCounters()
   {
      const std::wstring process = L"(pid_" + std::to_wstring(GetCurrentProcessId()) + L"_*)";
      if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS || PdhAddEnglishCounterW(query, (L"\\GPU Engine" + process + L"\\Running Time").c_str(), 0, &time) != ERROR_SUCCESS ||
         PdhAddEnglishCounterW(query, (L"\\GPU Process Memory" + process + L"\\Dedicated Usage").c_str(), 0, &memory) != ERROR_SUCCESS)
         Fail("the GPU's performance counters", 0);
   }

   ~GpuCounters() { PdhCloseQuery(query); }

   GpuCounters(const GpuCounters&) = delete;
   GpuCounters& operator=(const GpuCounters&) = delete;

   void Update() { PdhCollectQueryData(query); }

   // Of each engine, in 100 ns
   std::map<std::string, int64_t> GetTimes() const { return Read(time); }

   int64_t GetMemory() const
   {
      int64_t sum = 0;
      for (const auto& [name, bytes] : Read(memory))
         sum += bytes;
      return sum;
   }

private:
   // By the engine in the instance's name, "eng_0_engtype_3D". The memory has none.
   static std::map<std::string, int64_t> Read(PDH_HCOUNTER counter)
   {
      DWORD size = 0, count = 0;
      if (PdhGetRawCounterArrayW(counter, &size, &count, nullptr) != PDH_MORE_DATA)
         return {};
      std::vector<std::byte> data(size);
      auto* const items = reinterpret_cast<PDH_RAW_COUNTER_ITEM_W*>(data.data());
      std::map<std::string, int64_t> values;
      if (PdhGetRawCounterArrayW(counter, &size, &count, items) == ERROR_SUCCESS)
      {
         for (DWORD i = 0; i < count; i++)
         {
            const std::wstring_view instance_name = items[i].szName;
            std::string engine;
            for (const wchar_t character : instance_name.substr(std::min(instance_name.find(L"eng_"), instance_name.size())))
               engine += char(character);
            values[engine] += items[i].RawValue.FirstValue;
         }
      }
      return values;
   }

   PDH_HQUERY query = nullptr;
   PDH_HCOUNTER time = nullptr, memory = nullptr;
};

// The GPU's time for one of `Presenter::load`'s
double MeasureFill(Presenter& presenter)
{
   constexpr uint32_t FILLS = 3000; // Far more than the rest of the frame
   presenter.WaitForFrames();
   presenter.load = {.fills = FILLS};
   double fill_ms = 0.0;
   // The last one's: an idle GPU has low clocks at first, and is several times slower
   for (const int64_t begin = GetMicroseconds(); GetMicroseconds() - begin < 1'000'000;)
   {
      const int64_t start = GetMicroseconds();
      presenter.Present();
      presenter.WaitForFrames();
      fill_ms = double(GetMicroseconds() - start) / 1000.0 / FILLS;
   }
   presenter.load = {};
   printf("  16 MB take the GPU %.4f ms\n", fill_ms);
   return fill_ms;
}

// `state`: what Luma must tell of each frame, if anything
void Measure(Presenter& presenter, const char* what, const char* (*get_state)(), const std::string& state)
{
   constexpr uint32_t FRAMES = 400, KEPT = 70;
   SetEnvironmentVariableA("LUMA_TEST_PROBE", "1");
   GpuCounters counters;
   for (uint32_t i = 0; i < 120; i++)
      presenter.Present();
   counters.Update();
   presenter.blocked = {};
   const std::map<std::string, int64_t> gpu_times = counters.GetTimes();
   presenter.times.clear();
   presenter.SetTiming(true);
   uint32_t others = 0;
   std::vector<double> intervals;
   const int64_t start = GetMicroseconds();
   for (int64_t i = 0, before = start; i < FRAMES; i++)
   {
      presenter.Present();
      others += !state.empty() && get_state() != state;
      const int64_t now = GetMicroseconds();
      intervals.push_back(double(now - std::exchange(before, now)) / 1000.0);
   }
   const int64_t took = GetMicroseconds() - start;
   presenter.SetTiming(false);
   const auto blocked = presenter.blocked;
   const auto get_ms = [](int64_t us) { return double(us) / 1000.0 / FRAMES; };
   printf("  %s: the app waits %.2f ms for its frame of 2 before, %.2f in the acquire and %.2f in the present\n", what, get_ms(presenter.blocked.fence_us), get_ms(presenter.blocked.acquire_us), get_ms(presenter.blocked.present_us));
   counters.Update();
   double gpu_ms = 0.0, busiest_ms = 0.0;
   std::string engines;
   for (const auto& [engine, time] : counters.GetTimes())
   {
      const auto before = gpu_times.find(engine);
      const double engine_ms = double(time - (before == gpu_times.end() ? 0 : before->second)) / 10'000.0 / FRAMES;
      gpu_ms += engine_ms;
      busiest_ms = std::max(busiest_ms, engine_ms);
      if (engine_ms >= 0.01)
         engines += (engines.empty() ? "" : ", ") + engine + " " + std::to_string(engine_ms);
   }
   const double fps = 1e6 * FRAMES / double(took), frame_ms = 1000.0 / fps;
   printf("  %s: %.3f ms of the GPU per frame, %.1f frames per second, %lld MB of its memory\n", what, gpu_ms, fps, counters.GetMemory() >> 20);
   printf("  %s: all the process's work by Windows' counters, the provider's too, in ms per frame: %s. The busiest engine is idle for %.2f.\n", what, engines.c_str(), frame_ms - busiest_ms);
   std::ranges::sort(intervals);
   const double median = intervals[FRAMES / 2], p99 = intervals[FRAMES * 99 / 100];
   printf("  %s: a frame every %.2f ms, the median, and %.2f, the 99th percentile\n", what, median, p99);
   if (!state.empty())
      Report(others <= FRAMES / 100, std::string(what) + ", in all of the frames", std::to_string(others) + " of " + std::to_string(FRAMES) + " weren't \"" + state + "\"");

   // Each frame has a red of its own, which its generated ones don't have: their images are made from the one without the UI
   std::vector<int64_t> starts;
   Capture(KEPT, presenter.GetWidth());
   for (uint32_t i = 0; i < 2 * KEPT; i++)
   {
      presenter.red = 100 + i;
      starts.push_back(GetMicroseconds());
      presenter.Present();
   }
   presenter.red = 64;
   double latency = 0.0, in_flight = 0.0;
   std::vector<double> sorted;
   const double interval = double(starts.back() - starts.front()) / 1000.0 / double(starts.size() - 1);
   uint32_t found = 0;
   std::vector<char> known(starts.size());
   for (uint32_t i = 0; i < KEPT; i++)
   {
      PresentedImage image;
      if (!GetPresented(i, &image))
         break;
      const Color color = GetTexel(image, 10, 10);
      const long frame = std::lround(color[0] * 255.f) - 100;
      if (frame < 0 || frame >= long(starts.size()) || std::abs(color[1] - 0.5f) > 0.01f || std::exchange(known[size_t(frame)], char(1)) != 0)
         continue;
      latency += double(image.returned - starts[size_t(frame)]);
      sorted.push_back(double(image.returned - starts[size_t(frame)]) / 1000.0);
      in_flight += double(std::ranges::count_if(starts, [&](int64_t other) { return other > starts[size_t(frame)] && other < image.returned; }));
      found++;
   }
   printf("  %s: a frame is shown %.2f ms after the app starts it, which has started %.2f others by then (%u frames)\n", what, latency / std::max(found, 1u) / 1000.0, in_flight / std::max(found, 1u), found);
   // Read by now: the presents since then had the timed frames' objects
   double busy_ms = 0.0, between_ms = 0.0, within_ms = 0.0, end = presenter.times.front().begin;
   uint64_t last_frame = presenter.times.front().frame_id;
   for (const SubmissionTime& time : presenter.times)
   {
      (std::exchange(last_frame, time.frame_id) != time.frame_id ? between_ms : within_ms) += std::max(time.begin - end, 0.0);
      busy_ms += std::max(time.end - std::max(time.begin, end), 0.0);
      end = std::max(end, time.end);
   }
   for (double* const value : {&busy_ms, &between_ms, &within_ms})
      *value /= FRAMES;
   printf("  %s: the GPU has the app's submissions for %.2f ms per frame, and none of them for %.2f between two frames and %.2f within one. The provider's own work (DLSS-G's) and Luma's fall in those gaps, or overlap the app's submissions: neither tells alone how idle the GPU is.\n",
      what, busy_ms, between_ms, within_ms);
   std::ranges::sort(sorted);
   if (!sorted.empty())
      printf("  %s: latency median %.2f, 10%% %.2f, 90%% %.2f ms, a frame every %.2f ms meanwhile\n", what, sorted[sorted.size() / 2], sorted[sorted.size() / 10], sorted[sorted.size() * 9 / 10], interval);
   // For Check.py's fgcompare
   printf("  values: fps=%.2f median=%.3f p99=%.3f app_busy=%.3f gap_between=%.3f gap_within=%.3f engine_busy=%.3f engine_idle=%.3f latency=%.3f in_fence=%.3f in_acquire=%.3f in_present=%.3f\n", fps, median, p99, busy_ms, between_ms, within_ms, busiest_ms,
      frame_ms - busiest_ms, sorted.empty() ? 0.0 : sorted[sorted.size() / 2], get_ms(blocked.fence_us), get_ms(blocked.acquire_us), get_ms(blocked.present_us));
   Report(found > KEPT / 4, what, std::to_string(found) + " frames were found");
}

// The window with the focus: its process, class and title
std::string GetFocused()
{
   const HWND window = GetForegroundWindow();
   DWORD process_id = 0;
   char path[MAX_PATH] = "?", name[64] = "", title[64] = "";
   GetWindowThreadProcessId(window, &process_id);
   if (const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id))
   {
      DWORD length = MAX_PATH;
      QueryFullProcessImageNameA(process, 0, path, &length);
      CloseHandle(process);
   }
   GetClassNameA(window, name, sizeof(name));
   GetWindowTextA(window, title, sizeof(title));
   return std::string(path).substr(std::string_view(path).find_last_of('\\') + 1) + " " + std::to_string(process_id) + " (" + name + ", \"" + title + "\")";
}

// Only one window has the focus: the apps that generate take turns, each from a TakeFocus to EndFocusTurn or its end
HANDLE focus_turn = nullptr;
bool has_turn = false;

// Of Run.py: set when an app lost the focus. The others would lose it too, and take it from the user again.
HANDLE GetFocusLost()
{
   static const HANDLE lost = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, L"LumaTestFocusLost");
   return lost;
}

void EndFocusTurn()
{
   if (!std::exchange(has_turn, false))
      return;
   SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
   ReleaseMutex(focus_turn);
}

// DLSS-G only generates for the foreground window, and Windows gives it to the process of the last input. FSR needs no focus, but its images come out of order beside another app that generates.
void TakeFocus(HWND window)
{
   if (!std::exchange(has_turn, true))
   {
      if (!focus_turn)
         focus_turn = CreateMutexW(nullptr, FALSE, L"LumaTestFocus");
      DWORD result = WAIT_TIMEOUT;
      const uint64_t start = GetTickCount64();
      do
      {
         if (GetFocusLost() && WaitForSingleObject(GetFocusLost(), 0) == WAIT_OBJECT_0)
            Fail("not run: another app lost the focus, run this again without using the PC", 0);
         PumpMessages(); // Windows puts a window of its own, with the focus, over one that takes none for 5 seconds
         result = MsgWaitForMultipleObjects(1, &focus_turn, FALSE, 100, QS_ALLINPUT);
      } while ((result == WAIT_TIMEOUT || result == WAIT_OBJECT_0 + 1) && GetTickCount64() - start < 120'000);
      if (result != WAIT_OBJECT_0 && result != WAIT_ABANDONED_0) // Abandoned: by one that failed
         Fail("the others' apps didn't end their turns with the focus", result);
      SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS); // The images' order depends on the providers' threads, and other apps run beside it
   }
   for (int i = 0; i < 100 && GetForegroundWindow() != window; i++)
   {
      keybd_event(VK_MENU, 0, 0, 0);
      SetForegroundWindow(window);
      keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
      Sleep(25);
   }
   if (GetForegroundWindow() != window)
      Fail(("the window can't get the focus, " + GetFocused() + " has it").c_str(), 0);
}

// The user, or another program, can take it back: what fails after that says nothing about Luma, so the app ends
void CheckFocus(HWND window, const std::string& what)
{
   if (GetForegroundWindow() == window)
      return;
   if (GetFocusLost())
      SetEvent(GetFocusLost());
   Fail(("the focus, " + what + ": " + GetFocused() + " took it, and nothing is generated without it: run this again without using the PC").c_str(), 0);
}

// As in a game whose menus have no depth and motion vectors, with frames of any length and another window in front now and then. A wait that is never
// signaled ends the app: its fences and acquires have a limit.
void CheckStalls(Presenter& presenter, HWND window, void (*set)(bool, bool), const char* (*get_state)())
{
   char text[16] = "";
   const uint64_t seconds = GetEnvironmentVariableA("LUMA_TEST_SECONDS", text, sizeof(text)) != 0 ? strtoull(text, nullptr, 10) : 40;
   std::mt19937 random(1); // The same frames in each run
   const auto pick = [&](uint32_t first, uint32_t last) { return first + random() % (last - first + 1); };
   // The GPU's time for a fill, for a frame that takes it longer than Streamline waits for one (0.5 s), and Windows not long enough to reset the driver
   const double fill_ms = MeasureFill(presenter);
   uint32_t cycles = 0, frames = 0, spikes = 0, long_frames = 0, generated = 0;
   const auto play = [&](uint32_t count) {
      for (uint32_t i = 0; i < count; i++, frames++)
      {
         presenter.load = {.fills = pick(0, 2) ? 0 : pick(1, 12)};
         if (pick(1, 24) == 1)
         {
            spikes++;
            (pick(0, 1) ? presenter.load.before_submit_ms : presenter.load.before_present_ms) = pick(1, 16) == 1 ? pick(300, 2000) : pick(20, 80);
         }
         else if (pick(1, 200) == 1)
         {
            long_frames++;
            presenter.load.fills = uint32_t(pick(550, 900) / fill_ms);
         }
         presenter.Present();
      }
   };
   const uint64_t start = GetTickCount64();
   for (; GetTickCount64() - start < seconds * 1000; cycles++)
   {
      set(true, false);
      play(pick(1, 6));
      set(true, true);
      play(pick(4, 40));
      generated += std::string_view(get_state()).starts_with("generating");
      if (cycles % 16 == 15)
      {
         const HWND front = CreateAppWindow(L"Luma Vulkan frame generation test, the window in front", 200, 100, SW_SHOWNOACTIVATE, WS_EX_TOOLWINDOW);
         TakeFocus(front);
         play(20);
         DestroyWindow(front);
         TakeFocus(window);
      }
      if (cycles % 32 == 31)
      {
         printf("  %u cycles, %u frames, %u of them late, %u long on the GPU, after %llu s\n", cycles + 1, frames, spikes, long_frames, (GetTickCount64() - start) / 1000);
         fflush(stdout); // The app can end at any frame
      }
   }
   presenter.load = {};
   CheckFocus(window, "after the uneven frames");
   Report(generated > cycles / 2, "uneven frames", std::to_string(frames) + ", " + std::to_string(spikes) + " of them late, " + std::to_string(long_frames) + " long on the GPU, in " + std::to_string(cycles) + " cycles, " + std::to_string(generated) + " of which generated");
}
} // namespace

int main(int argc, char** argv)
{
   CrashReport::Install();
   RequireGpuLock();
   if (argc < 4)
      Fail("usage: nvidia|amd generates|idle <the module's vulkan-1.dll> [device extensions]", argc);
   const bool amd = strcmp(argv[1], "amd") == 0;
   const bool generates = strcmp(argv[2], "generates") == 0;
   SetEnvironmentVariableA("LUMA_TEST_FRAME_GENERATION", "1"); // The module's option
   const std::string_view mode = argc > 4 ? argv[4] : "";
   const bool bridge = mode.starts_with("bridge"), bridge_starts = mode == "bridgestarts", bridge_fails = mode == "bridgefails";
   const bool xess = mode.starts_with("xess"), xess_lost = mode == "xesslost", colors = mode == "colors", measure = mode == "measure", stall = mode == "stall", layers = mode == "ui", exclusive = mode == "exclusive";
   const bool once = mode == "once" || layers || exclusive || bridge_starts || bridge_fails || xess_lost || colors || measure || stall, fsr = mode == "fsr" || mode == "bridgefsr", transfer = mode == "transfer", compute = transfer || mode == "compute", d3d11 = mode.starts_with("d3d11"), only_other = mode == "other";
   const bool hdr = GetEnvironmentVariableA("LUMA_TEST_HDR", nullptr, 0) != 0; // The module's output mode
   if (d3d11)
      SetEnvironmentVariableA("LUMA_TEST_D3D11", "1");
   luma = LoadLibraryA(argv[3]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   // What the last present did, and the toggle (off, or as at the start), with or without the module's images
   const auto get_state = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaFrameGenerationState"));
   const auto get_reason = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaFrameGenerationReason"));
   const auto set = reinterpret_cast<void (*)(bool, bool)>(GetProcAddress(luma, "LumaFrameGenerationSet"));
   const auto upscales = reinterpret_cast<bool (*)()>(GetProcAddress(luma, "LumaFrameGenerationUpscales"));
   const auto shaders_ready = reinterpret_cast<bool (*)()>(GetProcAddress(luma, "LumaShadersReady"));
   const auto run_d3d11_dlss = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaD3D11Dlss"));
   const auto set_setting = reinterpret_cast<bool (*)(const char*, const char*)>(GetProcAddress(luma, "LumaSettingSet"));
   const auto trace = reinterpret_cast<TraceFunction>(GetProcAddress(luma, "LumaTrace"));
   const auto set_scene = reinterpret_cast<void (*)(VkBuffer, Scene::Jitter)>(GetProcAddress(luma, "LumaFrameGenerationScene"));
   const auto set_ui_inputs = reinterpret_cast<void (*)(uint32_t)>(GetProcAddress(luma, "LumaFrameGenerationUi"));
   const auto edit_swapchain = reinterpret_cast<void (*)(SwapchainEdit)>(GetProcAddress(luma, "LumaSwapchainEdit"));
   OverlayControl overlay;
   if (!get_state || !get_reason || !set || !upscales || !shaders_ready || !run_d3d11_dlss || !set_scene || !set_setting || !set_ui_inputs || !edit_swapchain || !overlay.Load(luma))
      Fail("the module isn't this test's", 0);
   if (const char* const error = xess || colors || measure ? DxgiCapture::Install() : nullptr)
      Fail(error, 0);
   ID3D11Device* d3d11_device = nullptr;
   if (d3d11)
   {
      const auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(LoadLibraryW(L"d3d11.dll"), "D3D11CreateDevice"));
      if (const HRESULT created = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d3d11_device, nullptr, nullptr); FAILED(created))
         Fail("D3D11CreateDevice", created);
   }

   App app;
   app.extensions.insert(app.extensions.end(), argv + 4 + (once || fsr || xess || compute || d3d11 || only_other || bridge), argv + argc);
   if (exclusive)
      app.extensions.push_back(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
   constexpr const wchar_t* TITLE = L"Luma Vulkan frame generation test";
   app.window = generates ? CreateAppWindow(TITLE, 640, 360, SW_SHOWNOACTIVATE, WS_EX_TOOLWINDOW) : CreateAppWindow(TITLE, 640, 360);
   CreateInstance("Luma frame generation test", VK_API_VERSION_1_2, measure || stall ? nullptr : &OnFrameGenerationMessage, measure || stall ? std::vector{"VK_LAYER_LUMA_present"} : std::vector{"VK_LAYER_LUMA_present", VALIDATION_LAYER}, exclusive ? std::vector{VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME} : std::vector<const char*>()); // What the first does is validated too
   const HMODULE layer_module = GetModuleHandleW(L"PresentLayer.dll");
   layer = {reinterpret_cast<PresentLayerCapture>(GetProcAddress(layer_module, "Capture")), reinterpret_cast<PresentLayerGet>(GetProcAddress(layer_module, "GetPresented")),
      reinterpret_cast<PresentLayerCountIdles>(GetProcAddress(layer_module, "CountIdles")), reinterpret_cast<PresentLayerRefusePass>(GetProcAddress(layer_module, "RefusePass")),
      reinterpret_cast<PresentLayerRefuseFramebuffer>(GetProcAddress(layer_module, "RefuseFramebuffer")),
      reinterpret_cast<PresentLayerHideCompute>(GetProcAddress(layer_module, "HideCompute")),
      reinterpret_cast<PresentLayerTakeResults>(GetProcAddress(layer_module, "TakeResults")), reinterpret_cast<PresentLayerMakeSuboptimal>(GetProcAddress(layer_module, "MakeSuboptimal")),
      reinterpret_cast<PresentLayerHoldShared>(GetProcAddress(layer_module, "HoldShared")),
      reinterpret_cast<PresentLayerLoseFrames>(GetProcAddress(layer_module, "LoseFrames")), reinterpret_cast<PresentLayerCountExclusive>(GetProcAddress(layer_module, "CountExclusive"))};
   if (!layer.capture || !layer.get || !layer.count_idles || !layer.refuse_pass || !layer.refuse_framebuffer || !layer.hide_compute || !layer.take_results || !layer.make_suboptimal || !layer.hold_shared || !layer.lose_frames || !layer.count_exclusive)
      Fail("PresentLayer.dll", 0);
   FindGpu(argv[1]);
   app.family = FindGraphicsFamily();
   app.present_family = compute ? FindComputeFamily() : app.family;
   if (app.present_family == UINT32_MAX)
      Fail("no queue without graphics", 0);
   if (transfer)
      layer.hide_compute();
   app.surface = CreateSurface(app.window, app.present_family);
   if (xess || stall || bridge)
   {
      app.image_count = 2;
      edit_swapchain(SwapchainEdit::SameCount);
   }
   const bool on_each_device = fsr || bridge || xess;
   const bool with_other = generates && !hdr && ((xess && !xess_lost) || fsr || only_other || mode == "bridgedlss");
   if (with_other)
   {
      const HWND other_window = CreateAppWindow(L"Luma Vulkan frame generation test, the other window", OTHER_EXTENT.width, OTHER_EXTENT.height, SW_HIDE);
      SetWindowPos(other_window, nullptr, 0, 500, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
      app.other_surface = CreateSurface(other_window, app.family);
   }

   const auto expect_d3d11_dlss = [&](const std::string& when) {
      if (mode != "d3d11dlss")
         return;
      const char* const error = run_d3d11_dlss();
      Report(!error, "D3D11's DLSS, " + when, error ? error : "upscales");
   };
   // The state after a few frames, or as soon as it's the wanted one: an SDK takes some to start
   const auto expect = [&](Presenter& presenter, const std::string& what, const std::string& wanted, int frames = 240) {
      std::string state;
      // The helper's start takes seconds, however many frames those are
      const uint64_t start = GetTickCount64();
      for (int i = 0; (i < frames || (bridge && GetTickCount64() - start < 20'000)) && state != wanted; i++)
      {
         presenter.Present();
         state = i < 8 ? "" : get_state(); // What it was before the step
      }
      CheckFocus(app.window, what);
      Report(state == wanted, what, state + (state == wanted ? "" : " instead of " + wanted));
   };
   // DLSS has nothing to do with whether frames are generated
   const auto expect_dlss = [&](Presenter& presenter, const std::string& what) {
      bool done = amd || GetEnvironmentVariableA("LUMA_TEST_NO_UPSCALER", nullptr, 0) != 0; // Check.py turned it off then
      const uint64_t start = GetTickCount64();
      // In the runs with the 64 bit helper it starts that first, whatever the mode
      for (int i = 0; (i < 240 || GetTickCount64() - start < 20'000) && !done; i++)
      {
         presenter.Present();
         done = i >= 8 && upscales();
      }
      Report(done, what + ", DLSS", done ? "upscales" : "doesn't upscale");
   };
   // Check.py knows the others' reasons
   const auto expect_none = [&](Presenter& presenter, const std::string& what, std::string_view reason) {
      for (int i = 0; i < 30; i++)
         presenter.Present();
      const std::string_view state = get_state();
      Report(state.starts_with("no provider: ") && state.contains(reason), what, std::string(state));
   };
   const auto expect_shown = [&](Presenter& presenter, const char* what, uint32_t width) {
      constexpr uint32_t COUNT = 4;
      Capture(COUNT, width);
      for (uint32_t i = 0; i < 2 * COUNT; i++)
         presenter.Present();
      PresentedImage image;
      const bool shown = GetPresented(COUNT - 1, &image);
      Color color = shown ? GetTexel(image, 10, 10) : Color{};
      const Color wanted = {0.25f, 0.5f, 0.75f};
      // XeSS-FG makes a flat image from the one without the UI alone, whose color is another. The app's is before it then.
      if (shown && xess && GetDifference(color, {0.502f, 0.251f, 0.125f}) < 0.003f && GetPresented(COUNT - 2, &image))
         color = GetTexel(image, 10, 10);
      char detail[64] = "isn't presented";
      if (shown)
         snprintf(detail, sizeof(detail), "shows %.3f, %.3f, %.3f", color[0], color[1], color[2]);
      Report(shown && GetDifference(color, wanted) < 0.003f, what, detail);
   };
   char inputs[4] = "";
   const std::string names = GetInputNames(GetEnvironmentVariableA("LUMA_TEST_UI_INPUTS", inputs, sizeof(inputs)) != 0 ? uint32_t(atoi(inputs)) : Scene::UI_INPUTS_DEFAULT);
   const std::string on = "generating 2 frames" + names, off = "presenting 1 frames";
   // Without generated frames for a reason of the provider's own, and the app's images are shown all the same
   const std::string idle = "presenting 1 frames" + names;
   const auto expect_reason = [&](Presenter& presenter, const std::string& what, std::string_view wanted) {
      std::string reason;
      const uint64_t start = GetTickCount64();
      double longest_ms = 0.0;
      while (GetTickCount64() - start < 20'000 && !reason.contains(wanted))
      {
         LARGE_INTEGER frequency, before, after;
         QueryPerformanceFrequency(&frequency);
         QueryPerformanceCounter(&before);
         presenter.Present();
         QueryPerformanceCounter(&after);
         longest_ms = std::max(longest_ms, 1000.0 * double(after.QuadPart - before.QuadPart) / double(frequency.QuadPart));
         reason = get_reason();
      }
      const std::string state = get_state();
      Report(reason.contains(wanted) && state == idle, what, state + ", " + reason + ", the longest present " + std::to_string(int(longest_ms)) + " ms");
      expect_shown(presenter, (what + ", the app's image").c_str(), presenter.GetWidth());
   };
   // The helper of frame generation: Luma has others for the upscalers and the shaders. The newest one: those of earlier swapchains can still be ending
   const auto open_helper = [] {
      using Query = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
      const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
      const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
      PROCESSENTRY32W entry = {.dwSize = sizeof(entry)};
      HANDLE found = nullptr;
      FILETIME newest = {};
      for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry))
      {
         if (entry.th32ParentProcessID != GetCurrentProcessId())
            continue;
         HANDLE process = OpenProcess(PROCESS_TERMINATE | PROCESS_SUSPEND_RESUME | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, entry.th32ProcessID);
         struct
         {
            USHORT length, size;
            const wchar_t* text;
            wchar_t buffer[1024];
         } line = {};
         constexpr int COMMAND_LINE = 60; // ProcessCommandLineInformation
         FILETIME created = {}, exited, kernel, user;
         if (process && query(process, COMMAND_LINE, &line, sizeof(line), nullptr) >= 0 && std::wstring_view(line.text, line.length / 2).contains(L"\" framegen ") &&
            GetProcessTimes(process, &created, &exited, &kernel, &user) && CompareFileTime(&created, &newest) > 0)
         {
            newest = created;
            std::swap(found, process);
         }
         if (process)
            CloseHandle(process);
      }
      CloseHandle(snapshot);
      return found;
   };
   const auto expect_helper_failures = [&](Presenter& presenter) {
      const auto suspend = reinterpret_cast<LONG(NTAPI*)(HANDLE)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSuspendProcess"));
      for (const bool ends : {true, false})
      {
         const std::string what = ends ? "a helper that ends" : "a helper that doesn't answer";
         const HANDLE helper = open_helper();
         Report(helper && (ends ? TerminateProcess(helper, 9) != 0 : suspend(helper) >= 0), what, helper ? "found" : "there is none");
         if (!helper)
            return;
         expect_reason(presenter, what, ends ? "its helper stopped" : "its helper doesn't answer");
         const ULONGLONG stopped = GetTickCount64();
         const bool has_ended = WaitForSingleObject(helper, 60'000) == WAIT_OBJECT_0;
         const ULONGLONG took = GetTickCount64() - stopped;
         Report(has_ended && took < 5000, what + ", its process", (has_ended ? "ended after " : "is still there after ") + std::to_string(took) + " ms");
         CloseHandle(helper);
         set(false, true);
         expect(presenter, what + ", turned off", off);
         set(true, true);
         expect(presenter, what + ", turned on again", on);
      }
      shaders_ready(); // Takes away the messages about the helper, which are over the images that later steps compare
      const HWND front = CreateAppWindow(L"Luma Vulkan frame generation test, the window in front", 200, 100, SW_SHOWNOACTIVATE, WS_EX_TOOLWINDOW);
      TakeFocus(front);
      expect_reason(presenter, "with another window in front", "The game's window isn't in front");
      DestroyWindow(front);
      TakeFocus(app.window);
      expect(presenter, "in front again", on);
   };
   // Its presents go past the provider, whose swapchain the app keeps
   const auto expect_detached = [&](Presenter& presenter, const std::string& where) {
      overlay.set(true, 203.f);
      overlay.detach(true);
      for (int i = 0; i < 60 && !overlay.GetWindow(); i++)
         presenter.Present();
      const HWND window = overlay.GetWindow();
      Report(window, "the detached overlay" + where, window ? "has its window" : "has no window");
      for (int i = 0; i < 8; i++)
         presenter.Present();
      TakeFocus(app.window); // From the overlay's
      expect(presenter, "with the detached overlay" + where, on);
      CheckImages(presenter, set_scene, fsr, ", with the detached overlay" + where, false, xess);
      CheckFocus(app.window, "with the detached overlay");
      RECT client = {};
      GetClientRect(window, &client);
      layer.capture(4, uint32_t(client.right));
      PresentedImage image;
      bool shown = false;
      for (int i = 0; i < 120 && !shown; i++)
      {
         presenter.Present();
         shown = layer.get(3, &image);
      }
      Report(shown && image.extent.height == uint32_t(client.bottom), "the overlay's own window" + where, shown ? "is presented" : "isn't presented");
      overlay.detach(false);
      overlay.set(false, 203.f);
      for (int i = 0; i < 8; i++)
         presenter.Present();
      Report(!overlay.GetWindow(), "the overlay put back" + where, overlay.GetWindow() ? "still has its window" : "is closed");
      TakeFocus(app.window);
   };
   const auto wait_until_closed = [](Presenter& presenter) {
      printf("ready\n");
      fflush(stdout);
      WatchStdin();
      while (!quit)
         presenter.Present();
   };
   const auto report_end = [] {
      Report(validation_errors == 0, "validation", std::to_string(validation_errors) + " errors, " + std::to_string(sdk_errors) + " of the SDK's own, " + std::to_string(sleep_races) + " of its sleep and present");
      printf("%d failures\n", failures);
      fflush(stdout);
      return failures ? 1u : 0u;
   };
   {
      Presenter presenter(app);
      presenter.CreateSwapchain(640, 360);
      if (bridge_fails || bridge_starts || generates)
         TakeFocus(app.window); // Before the first present, where FSR starts
      const uint64_t start = GetTickCount64();
      while (!shaders_ready() && GetTickCount64() - start < 60'000)
      {
         presenter.Present();
         Sleep(10);
      }
      for (int i = 0; i < 8; i++) // The message comes in a present
         presenter.Present();
      Report(shaders_ready(), "Luma's shaders", "ready after " + std::to_string(GetTickCount64() - start) + " ms");
      if (colors)
      {
         const std::string name = std::string("colors_") + (generates ? "provider" : "driver");
         if (generates) // The provider's swapchain stays, without images of its own
         {
            set(false, true);
            expect(presenter, "the provider's swapchain, turned off", off);
         }
         WriteColors(presenter, set_scene, (name + ".bin").c_str());
         app.format = VK_FORMAT_B8G8R8A8_SRGB;
         presenter.CreateSwapchain(640, 360);
         if (generates)
            expect(presenter, "the provider's sRGB swapchain", off);
         WriteColors(presenter, set_scene, (name + "_srgb.bin").c_str());
         app.format = VK_FORMAT_B8G8R8A8_UNORM;
      }
      else if (measure)
      {
         uint32_t width = 2560, height = 1440;
         char size[32] = "";
         if (GetEnvironmentVariableA("LUMA_TEST_SIZE", size, sizeof(size)) != 0)
            sscanf_s(size, "%ux%u", &width, &height);
         presenter.CreateSwapchain(width, height);
         // As a game that the GPU limits: its time for a frame
         char load[16] = "";
         if (GetEnvironmentVariableA("LUMA_TEST_LOAD_MS", load, sizeof(load)) != 0)
         {
            char busy[16] = "3";
            GetEnvironmentVariableA("LUMA_TEST_BUSY_MS", busy, sizeof(busy));
            // To compare two builds of Luma: what one adds to a present would be measured as a part of the fills
            char fill[16] = "";
            const double fill_ms = GetEnvironmentVariableA("LUMA_TEST_FILL_MS", fill, sizeof(fill)) != 0 ? atof(fill) : MeasureFill(presenter);
            presenter.load = {.fills = uint32_t(atof(load) / fill_ms), .busy_ms = uint32_t(atoi(busy))};
         }
         char part[8] = "";
         GetEnvironmentVariableA("LUMA_TEST_MEASURE", part, sizeof(part));
         const bool only_on = strcmp(part, "on") == 0, only_off = strcmp(part, "off") == 0;
         if (generates)
         {
            expect(presenter, "generation", on);
            if (!only_off)
               Measure(presenter, "generating", get_state, only_on ? on : "");
            if (only_on || only_off)
               CheckFocus(app.window, "while it was measured");
         }
         if (generates && !only_on)
         {
            set(false, true);
            expect(presenter, "turned off", off);
         }
         if (!generates || !only_on)
            Measure(presenter, generates ? "the provider's swapchain, turned off" : "the driver's swapchain", get_state, only_off && generates ? off : "");
      }
      else if (layers)
      {
         expect(presenter, "generation", on);
         CheckLayers(presenter, set_scene, set_ui_inputs, set_setting, get_state, hdr);
         CheckFocus(app.window, "after the images");
      }
      else if (exclusive)
      {
         VkSurfaceFullScreenExclusiveWin32InfoEXT monitor = {.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT, .hmonitor = MonitorFromWindow(app.window, MONITOR_DEFAULTTONEAREST)};
         const VkSurfaceFullScreenExclusiveInfoEXT info = {.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT, .pNext = &monitor, .fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_APPLICATION_CONTROLLED_EXT};
         expect(presenter, "a swapchain that doesn't ask for exclusive fullscreen", on);
         for (const bool asks : {false, true, true, false})
         {
            const std::string name = asks ? "one that asks for exclusive fullscreen" : "one that doesn't ask";
            app.swapchain_chain = asks ? &info : nullptr;
            presenter.CreateSwapchain(640, 360);
            const uint32_t calls = layer.count_exclusive();
            const bool succeeds = presenter.AcquireExclusive();
            expect(presenter, name, on);
            const bool succeeds_later = presenter.AcquireExclusive();
            expect(presenter, name + ", after its calls", on);
            const uint32_t passed = layer.count_exclusive() - calls;
            Report(succeeds && succeeds_later && passed == 0, name + ", its calls", (succeeds && succeeds_later ? "succeed, " : "fail, ") + std::to_string(passed) + " reach the driver");
         }
      }
      else if (stall)
      {
         presenter.CreateSwapchain(2560, 1440);
         expect(presenter, "generation", on);
         CheckStalls(presenter, app.window, set, get_state);
         set(true, true);
         expect(presenter, "after the uneven frames", on);
      }
      else if (xess_lost)
      {
         expect(presenter, "generation", on);
         // As behind another window in fullscreen: the presents go on
         DxgiCapture::outcome = DxgiCapture::Outcome::Occluded;
         for (int i = 0; i < 30; i++)
            presenter.Present();
         expect(presenter, "while nobody sees it, without generated frames", idle);
         DxgiCapture::outcome = DxgiCapture::Outcome::Real;
         expect(presenter, "seen again", on);
         // The validation layer tells what goes too early, and what never goes
         layer.hold_shared(true);
         presenter.DestroySwapchain();
         layer.hold_shared(false);
         presenter.CreateSwapchain(640, 360);
         expect(presenter, "after a swapchain whose frames the GPU wasn't done with", on);
         DxgiCapture::LoseDevice();
         presenter.replacements = 1;
         const uint64_t lost = GetTickCount64();
         expect_none(presenter, "its D3D12 device is lost", "restart the game");
         const uint64_t took = GetTickCount64() - lost;
         Report(presenter.replacements == 0 && took < 5000, "the app is told, and waits for nothing", std::to_string(took) + " ms");
         expect_shown(presenter, "the app's image in the driver's swapchain", presenter.GetWidth());
      }
      else if (bridge_fails)
         expect_reason(presenter, "generation that can't start", "It's off: ");
      else if (bridge_starts)
         expect(presenter, "generation", on);
      else if (generates)
      {
         expect(presenter, "generation", on);
         if (!trace)
            Fail("LumaTrace", 0);
         // The shown image and the one without the UI. Not the provider's own presents.
         const std::string traced = CheckTracedFrame(trace, [&] { presenter.Present(); }, 2);
         Report(traced.empty(), "a captured frame", traced.empty() ? "ends once, with both compositions" : traced);
         if (!d3d11 && !only_other) // The first run's
         {
            CheckImages(presenter, set_scene, fsr, "", false, xess);
            CheckImages(presenter, set_scene, fsr, ", with a jittered camera", true, xess);
            CheckFocus(app.window, "after the images");
         }
         if (with_other)
         {
            expect_detached(presenter, "");
            presenter.CreateOther();
            presenter.CreateSwapchain(640, 360); // Luma's size is the last one's
            expect(presenter, "with another swapchain in the same presents", on);
            CheckImages(presenter, set_scene, fsr, ", with another swapchain", false, xess);
            expect_shown(presenter, "the other swapchain", OTHER_EXTENT.width);
            presenter.DestroyOther();
            presenter.CreateOther(true);
            presenter.CreateSwapchain(640, 360);
            expect(presenter, "with another window's own presents", on);
            CheckImages(presenter, set_scene, fsr, ", with another window's own presents", false, xess);
            expect_shown(presenter, "the other window", OTHER_EXTENT.width);
            expect_detached(presenter, " of the other window");
            // NVIDIA's driver 610.88 reads a null pointer in vkDestroyDevice once DLSS-G has generated and another swapchain was made beside its own,
            // presented or not. The device is left to the process's end there, so nothing checks that a game with two windows closes. A newer driver goes on.
            VkPhysicalDeviceProperties properties = {};
            vkGetPhysicalDeviceProperties(physical_device, &properties);
            constexpr uint32_t CRASHING_DRIVER = 610u << 22 | 88u << 14;
            if (only_other && properties.driverVersion <= CRASHING_DRIVER)
            {
               printf("  skipped: the end of a device with two swapchains after DLSS-G, NVIDIA's driver up to 610.88 crashes in it\n");
               wait_until_closed(presenter);
               presenter.DestroySwapchain();
               presenter.DestroyOther();
               TerminateProcess(GetCurrentProcess(), report_end()); // ExitProcess would run the destructors of what uses the device
            }
            presenter.DestroyOther();
         }
         if (bridge && !hdr)
            expect_helper_failures(presenter);
         set(false, true);
         expect(presenter, "turned off", off);
         set(true, true);
         expect(presenter, "turned on again", on);
         set(true, false);
         expect(presenter, "a frame without depth and motion vectors", off);
         set(true, true);
         expect(presenter, "with them again", on);
         const uint32_t idles = layer.count_idles();
         presenter.CreateSwapchain(800, 450, false);
         Report(layer.count_idles() == idles, "a new swapchain", "is made without a wait for the whole device, whose queues other threads can be using");
         if (on_each_device)
            layer.refuse_framebuffer(); // That of the first image without the UI, which the image's next present makes again
         expect(presenter, "a new swapchain in place of the old one", on);
         presenter.DestroySwapchain();
         if (on_each_device)
         {
            layer.refuse_pass(); // Composition's, once the provider has a swapchain
            presenter.CreateSwapchain(720, 400);
            expect_shown(presenter, "the app's own swapchain when Luma can't draw to the provider's", 720);
            presenter.DestroySwapchain(); // The library can't replace a swapchain that isn't its own
         }
         presenter.CreateSwapchain(720, 400);
         expect(presenter, "a new swapchain after the old one", on);
         set(false, true);
         presenter.CreateSwapchain(640, 360);
         expect(presenter, "a new swapchain while it's off", off);
         set(true, true);
         expect(presenter, "turned on after it", on);
         if (fsr || xess)
         {
            // The library's thread has frames it can't present any more then
            constexpr VkExtent2D SIZES[] = {{800, 450}, {560, 320}, {720, 400}, {640, 360}, {800, 450}, {640, 360}};
            for (size_t i = 0; i < std::size(SIZES); i++)
            {
               const std::string name = "the window resized to " + std::to_string(SIZES[i].width);
               DriverResults driver;
               layer.take_results(&driver);
               presenter.acquires_again = bridge || xess;
               const std::string told = presenter.Resize(SIZES[i].width, SIZES[i].height);
               layer.take_results(&driver);
               printf("  the driver's presents: %u succeed, %u suboptimal, %u out of date. Its acquires: %u, %u, %u.\n", driver.presents.succeeded, driver.presents.suboptimal, driver.presents.out_of_date,
                  driver.acquires.succeeded, driver.acquires.suboptimal, driver.acquires.out_of_date);
               const bool tells = xess || driver.presents.suboptimal + driver.presents.out_of_date + driver.acquires.suboptimal + driver.acquires.out_of_date != 0;
               Report(tells ? told == "out of date" || told == "suboptimal" : told.empty(), name + ", what the app is told", told.empty() ? "nothing, it sees the window's size" : told);
               if ((bridge || xess) && told == "out of date")
                  Report(presenter.next_acquire == VK_ERROR_OUT_OF_DATE_KHR, name + ", its next acquire", "result " + std::to_string(presenter.next_acquire));
               expect(presenter, name, on);
               if (!hdr)
                  expect_shown(presenter, (name + ", its images").c_str(), SIZES[i].width);
               if (i == 3) // The scene has the first swapchain's size, and Check.py reads the flat color's images at the end
                  CheckImages(presenter, set_scene, fsr, ", after the window's sizes", false, xess);
            }
            // As a driver's that scales the images: nothing may keep it from the app
            for (const bool generated : xess ? std::vector<bool>() : std::vector{true, false})
            {
               const std::string name = generated ? "a suboptimal present" : "a suboptimal present while it's off";
               set(generated, true);
               expect(presenter, name, generated ? on : off);
               for (const bool suboptimal : {true, false})
               {
                  layer.make_suboptimal(suboptimal);
                  for (int j = 0; j < 8; j++) // The library's thread has some of before
                     presenter.Present();
                  presenter.results = {};
                  for (int j = 0; j < 8; j++)
                     presenter.Present();
                  const ResultCounts& results = presenter.results;
                  Report((suboptimal ? results.suboptimal : results.succeeded) == 8, name + (suboptimal ? "" : ", and after it"), std::to_string(results.succeeded) + " presents succeed, " + std::to_string(results.suboptimal) + " are suboptimal");
               }
            }
            set(true, true);
            expect(presenter, "turned on after them", on);
         }
         // On a display whose HDR is on already: Luma would turn it on
         for (const char* const output : GetEnvironmentVariableA("LUMA_TEST_SWITCHES", nullptr, 0) != 0 ? std::vector{"HDR10", "SDR"} : std::vector<const char*>())
         {
            const std::string name = std::string("switched to ") + output;
            presenter.replacements = 1;
            set_setting("Luma.Display.OutputMode", output);
            expect(presenter, name, on);
            Report(presenter.replacements == 0, name + ", its swapchain", presenter.replacements ? "is still the old one" : "was made again");
         }
      }
      else
      {
         expect_none(presenter, "without a provider", "");
         presenter.CreateSwapchain(800, 450);
         expect_none(presenter, "without a provider, another swapchain", "");
      }
      if (!colors && !measure)
         expect_dlss(presenter, "the first device");
      expect_d3d11_dlss("with the first device");
      wait_until_closed(presenter);
   }
   EndFocusTurn();
   expect_d3d11_dlss("after the first device");
   for (const std::string what : once ? std::vector<const char*>() : std::vector{"another device", "a third one"})
   {
      // Streamline has one device per process
      app.uses_instance_functions = what == "a third one";
      Presenter presenter(app);
      presenter.CreateSwapchain(640, 360);
      if (app.uses_instance_functions)
         presenter.SetHdrMetadata();
      if (generates && on_each_device)
      {
         TakeFocus(app.window);
         expect(presenter, what, on);
         EndFocusTurn();
      }
      else
         expect_none(presenter, what, generates ? "restart the game" : "");
      expect_dlss(presenter, what);
      if (bridge && generates && what == "a third one")
      {
         DriverResults driver;
         presenter.WaitIdle();
         layer.take_results(&driver);
         layer.lose_frames();
         const bool told = presenter.IsToldLost();
         presenter.WaitIdle(); // And for Luma's threads
         layer.take_results(&driver);
         Report(told, "a frame that is never drawn", told ? "the app is told that the device is lost" : "the app isn't told");
         Report(driver.presents.succeeded + driver.presents.suboptimal + driver.presents.out_of_date == 0 && driver.acquires.succeeded + driver.acquires.suboptimal == 0, "a frame that is never drawn, the driver",
            "gets " + std::to_string(driver.presents.succeeded) + " presents and " + std::to_string(driver.acquires.succeeded) + " acquires");
      }
   }
   expect_d3d11_dlss("after the last device");
   vkDestroySurfaceKHR(instance, app.surface, nullptr);
   if (with_other)
      vkDestroySurfaceKHR(instance, app.other_surface, nullptr);
   if (d3d11_device)
      d3d11_device->Release();
   ExitProcess(report_end());
}
