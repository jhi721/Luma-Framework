// What Luma presents to an app's swapchains, and what it does when a driver without memory refuses a submit: it may lose a frame, but no fence or
// semaphore of its own may be waited for that nothing signals. PresentLayer.cpp refuses the submits, looks for those waits and keeps the images.
// With "surface": what Luma asks of the surface and the driver for an app's swapchain, on a display and a surface that only the test has.
// With "reshade": what a ReShade's effects see and change, and who draws on top, with the test's own (ReShadeLayer.cpp) or the real one as ReShade64.dll.
// "reshadelayer": the same one enabled by the app, as one that is installed for it. Both present until stdin closes, for the trace.
// "publishing": only composition with a mod's shader, for the module's Publishing build.
// Usage: DisplayTest.exe nvidia|amd <the module's vulkan-1.dll> [surface|publishing|reshade|reshadelayer]. Exit code: the failures.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "OverlayControl.hpp"
#include "PresentLayer.hpp"
#include "ReShadeLayer.hpp"
#include "TracedFrame.hpp"

namespace {
constexpr VkExtent2D EXTENT = {640, 360}, OTHER_EXTENT = {320, 180};
constexpr VkClearColorValue COLOR = {.float32 = {64.f / 255.f, 128.f / 255.f, 191.f / 255.f, 1.f}}; // Exact in 8 bits: the queues round the values between differently
using Color = std::array<int, 3>;

struct Layer
{
   PresentLayerCapture capture = nullptr;
   PresentLayerGet get = nullptr;
   PresentLayerRefusePass refuse_pass = nullptr;
   PresentLayerTrack track = nullptr;
   PresentLayerRefuseSubmit refuse_submit = nullptr;
   PresentLayerRefuseSubmitAfterPresent refuse_submit_after_present = nullptr;
   PresentLayerGetCounts get_counts = nullptr;
   PresentLayerGetCreated get_created = nullptr;
   PresentLayerRefuseSurfaces refuse_surfaces = nullptr;
   PresentLayerSlowPresents slow_presents = nullptr;
   PresentLayerCountIdles count_idles = nullptr;
   PresentLayerHold hold = nullptr;
   PresentLayerHasSwapchain has_swapchain = nullptr;
};

Layer layer;

LayerCounts GetCounts()
{
   LayerCounts counts;
   layer.get_counts(&counts);
   return counts;
}

struct Frame
{
   VkCommandBuffer commands = VK_NULL_HANDLE;
   VkSemaphore acquired = VK_NULL_HANDLE;
   VkFence done = VK_NULL_HANDLE;
};

// A window's swapchain, which the app clears and presents on one queue
struct Presenter
{
   Presenter(VkSurfaceKHR surface, uint32_t family) : surface(surface), queue(GetQueue(family))
   {
      const VkCommandPool pool = CreateCommandPool(family);
      for (Frame& frame : frames)
         frame = {AllocateCommands(pool), CreateSemaphoreObject(), CreateFence(VK_FENCE_CREATE_SIGNALED_BIT)};
   }

   // In place of the last one, which goes
   void Create(VkSwapchainCreateInfoKHR info)
   {
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      info.oldSwapchain = handle;
      const VkSwapchainKHR old = std::exchange(handle, CreateSwapchain(info));
      vkDestroySwapchainKHR(device, old, nullptr);
      images = GetSwapchainImages(handle);
      width = info.imageExtent.width;
      while (rendered.size() < images.size())
         rendered.push_back(CreateSemaphoreObject());
   }

   void Destroy()
   {
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      vkDestroySwapchainKHR(device, std::exchange(handle, VK_NULL_HANDLE), nullptr);
   }

   void Present(size_t count = 1)
   {
      for (size_t i = 0; i < count; i++)
         Check(TryPresent(), "vkQueuePresentKHR");
   }

   VkResult TryPresent()
   {
      PumpMessages();
      Frame& frame = frames[++frame_id % 2];
      WaitAndReset(frame.done);
      uint32_t image = 0;
      Check(vkAcquireNextImageKHR(device, handle, 5'000'000'000, frame.acquired, VK_NULL_HANDLE, &image), "vkAcquireNextImageKHR");
      Begin(frame.commands);
      ClearForPresent(frame.commands, images[image], COLOR);
      if (more)
         more(frame.commands);
      End(frame.commands);
      Submit(queue, frame.commands, frame.acquired, rendered[image], frame.done);
      const VkPresentInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &rendered[image],
         .swapchainCount = 1,
         .pSwapchains = &handle,
         .pImageIndices = &image,
         .pResults = &presented};
      return vkQueuePresentKHR(queue, &info);
   }

   // Of the next present
   PresentedImage Capture()
   {
      layer.capture(1, width);
      Present();
      PresentedImage image;
      if (!layer.get(0, &image))
         Fail("nothing was presented", width);
      return image;
   }

   // Of the next image. None may be black, the first ones of a 32 bit app without a full cache neither.
   Color GetColor();

   VkSurfaceKHR surface = VK_NULL_HANDLE;
   VkQueue queue = VK_NULL_HANDLE;
   Frame frames[2];
   uint64_t frame_id = 0;
   VkSwapchainKHR handle = VK_NULL_HANDLE;
   uint32_t width = 0; // Of what the driver gets
   VkResult presented = VK_SUCCESS; // The swapchain's own result of the last present
   std::vector<VkImage> images;
   std::vector<VkSemaphore> rendered; // One per image
   std::function<void(VkCommandBuffer)> more; // Of the app's commands
};

// Code values. SDR's are those of 8 bits.
Color GetTexel(const PresentedImage& image, uint32_t texel)
{
   const uint32_t value = image.pixels[texel];
   if (image.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
      return {int(value & 0x3FF), int(value >> 10 & 0x3FF), int(value >> 20 & 0x3FF)};
   return {int(value >> 16 & 0xFF), int(value >> 8 & 0xFF), int(value & 0xFF)}; // B8G8R8A8_UNORM
}

Color Presenter::GetColor()
{
   const Color color = GetTexel(Capture(), width + 1);
   if (color == Color())
      Report(false, "an image", "is black, " + std::to_string(width) + " wide");
   return color;
}

// COLOR, which has gamma 2.2, at the run's paper white: as BT.2020 in PQ's 10 bits, or as it is in 8
Color GetComposed(bool hdr, double paper_white_nits = 203.)
{
   if (!hdr)
      return {64, 128, 191};
   constexpr double TO_BT2020[3][3] = {{0.6274039, 0.3292830, 0.0433131}, {0.0690973, 0.9195404, 0.0113623}, {0.0163914, 0.0880133, 0.8955953}};
   Color composed = {};
   for (size_t row = 0; row < 3; row++)
   {
      double nits = 0.;
      for (size_t channel = 0; channel < 3; channel++)
         nits += TO_BT2020[row][channel] * std::pow(double(COLOR.float32[channel]), 2.2) * paper_white_nits;
      const double y = std::pow(nits / 10000., 0.1593017578125);
      composed[row] = int(std::lround(std::pow((0.8359375 + 18.8515625 * y) / (1. + 18.6875 * y), 78.84375) * 1023.));
   }
   return composed;
}

bool IsNear(const Color& color, const Color& wanted, int tolerance)
{
   return std::ranges::equal(color, wanted, [&](int a, int b) { return std::abs(a - b) <= tolerance; });
}

std::string ToString(const Color& color)
{
   return std::to_string(color[0]) + ", " + std::to_string(color[1]) + ", " + std::to_string(color[2]);
}

int GetBrightest(const PresentedImage& image)
{
   int brightest = 0;
   for (uint32_t texel = 0; texel < image.extent.width * image.extent.height; texel++)
      brightest = std::max(brightest, std::ranges::max(GetTexel(image, texel)));
   return brightest;
}

// The n-th submit of a present fails. The ones after it, and the end of the swapchain, must go on. Every image was presented before: one that
// isn't composed is shown as it was.
void CheckRefusedSubmit(Presenter& presenter, uint32_t submit, const std::string& name)
{
   const Color before = presenter.GetColor();
   presenter.Present(presenter.images.size() * 2);
   const LayerCounts old = GetCounts();
   layer.refuse_submit(submit);
   presenter.Present();
   layer.refuse_submit(0);
   // An image that couldn't go back to the app's queue is only ordered by the present and the next acquire, which validation doesn't follow for Luma's images
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
   presenter.Present(presenter.images.size() * 2);
   const Color after = GetTexel(presenter.Capture(), EXTENT.width + 1);
   presenter.Create(GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height));
   const LayerCounts now = GetCounts();
   Report(now.refused_submits == old.refused_submits + 1, name + " is refused", std::to_string(now.refused_submits - old.refused_submits) + " were");
   Report(now.dead_waits == old.dead_waits, name + " fails, its fence", std::to_string(now.dead_waits - old.dead_waits) + " waits that nothing ends");
   Report(now.dead_semaphores == old.dead_semaphores, name + " fails, the present", std::to_string(now.dead_semaphores - old.dead_semaphores) + " semaphores that nothing signals");
   Report(after == before, name + " fails, the next frames", ToString(after) + ", before " + ToString(before));
}

// The same at a swapchain's first present, whose image has no layout yet: validation reports one that is presented without. One submit more, of `submits`,
// gives it.
void CheckRefusedFirst(Presenter& presenter, uint32_t submit, uint32_t submits, const std::string& name)
{
   const Color before = presenter.GetColor();
   presenter.Create(GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height));
   const LayerCounts old = GetCounts();
   layer.refuse_submit(submit);
   presenter.Present();
   layer.refuse_submit(0);
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
   const LayerCounts now = GetCounts();
   Report(now.refused_submits == old.refused_submits + 1 && now.submits == old.submits + submits, name + " is refused at the first present",
      std::to_string(now.submits - old.submits) + " submits instead of " + std::to_string(submits));
   Report(now.dead_semaphores == old.dead_semaphores, name + " fails, the first present", std::to_string(now.dead_semaphores - old.dead_semaphores) + " semaphores that nothing signals");
   presenter.Present(presenter.images.size() * 2);
   const Color after = presenter.GetColor();
   Report(after == before, name + " fails, the frames after the first", ToString(after) + ", before " + ToString(before));
}

SIZE GetClientSize(HWND window)
{
   RECT rect = {};
   GetClientRect(window, &rect);
   return {rect.right, rect.bottom};
}

// What the overlay's own window shows: one that the GPU or the display has no room for is left out, so it takes some of the app's presents
PresentedImage CaptureOverlay(Presenter& presenter, HWND window)
{
   PresentedImage image;
   for (int i = 0; i < 120 && image.pixels == nullptr; i++)
   {
      layer.capture(1, uint32_t(GetClientSize(window).cx));
      presenter.Present();
      layer.get(0, &image);
   }
   return image;
}

// Whether it's the overlay in SDR: mostly its background (Style::Colors::WINDOW), with bright text
std::string FindOverlay(const PresentedImage& image)
{
   const uint32_t count = image.extent.width * image.extent.height;
   uint32_t background = 0;
   for (uint32_t texel = 0; texel < count; texel++)
      background += IsNear(GetTexel(image, texel), {17, 18, 21}, 1);
   const int brightest = count > 0 ? GetBrightest(image) : 0;
   if (image.format != VK_FORMAT_B8G8R8A8_UNORM || image.color_space != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
      return "it isn't SDR";
   return background > count / 3 && brightest > 180 ? "" : std::to_string(background) + " of " + std::to_string(count) + " are its background, the brightest is " + std::to_string(brightest);
}

// Every texel is the app's color
bool IsApps(const PresentedImage& image, const Color& color)
{
   for (uint32_t texel = 0; texel < image.extent.width * image.extent.height; texel++)
   {
      if (!IsNear(GetTexel(image, texel), color, 1))
         return false;
   }
   return true;
}

// A 32 bit app's shaders compile while it runs, and a toast over its image says for some seconds that they have
PresentedImage CaptureWithoutToast(Presenter& presenter, const Color& color)
{
   const auto are_compiled = [] {
      std::ifstream log("Luma\\Luma.log");
      return std::string(std::istreambuf_iterator<char>(log), {}).contains("failed for Vulkan");
   };
   for (const uint64_t start = GetTickCount64(); !are_compiled() && GetTickCount64() - start < 60000;)
      presenter.Capture();
   for (int i = 0; i < 10; i++) // The toast starts with one of these
      presenter.Capture();
   PresentedImage image = presenter.Capture();
   for (const uint64_t start = GetTickCount64(); !IsApps(image, color) && GetTickCount64() - start < 15000;)
      image = presenter.Capture();
   return image;
}

// Until the overlay's own window is there with an image, or gone
HWND PresentUntil(Presenter& presenter, const OverlayControl& overlay, bool has_window)
{
   for (int i = 0; i < 60 && (overlay.GetWindow() != nullptr) != has_window; i++)
      presenter.Present();
   presenter.Present(4);
   return overlay.GetWindow();
}

void CheckDetached(Presenter& presenter, const OverlayControl& overlay, const Color& color, const std::string& name)
{
   const HWND window = PresentUntil(presenter, overlay, true);
   const PresentedImage image = window ? CaptureOverlay(presenter, window) : PresentedImage();
   const std::string error = image.pixels ? FindOverlay(image) : "nothing is presented to it";
   Report(error.empty(), name + ", its window", error.empty() ? std::to_string(image.extent.width) + "x" + std::to_string(image.extent.height) : error);
   Report(IsApps(presenter.Capture(), color), name + ", the app's image", "all of it the app's");
}

void CheckAttached(Presenter& presenter, const OverlayControl& overlay, const Color& color, const std::string& name)
{
   const HWND window = PresentUntil(presenter, overlay, false);
   Report(!window && !IsApps(presenter.Capture(), color), name + ", the app's image", window ? "the overlay still has its own window" : "has the overlay");
}

// The overlay is open in the app's window, and stays open there
void CheckDetaching(Presenter& presenter, const OverlayControl& overlay, const Color& color)
{
   CheckAttached(presenter, overlay, color, "the attached overlay");
   const LayerCounts start = GetCounts();
   const uint32_t idles = layer.count_idles();
   overlay.detach(true);
   CheckDetached(presenter, overlay, color, "the detached overlay");
   VkSwapchainCreateInfoKHR created = {};
   layer.get_created(&created);
   Report(created.presentMode == VK_PRESENT_MODE_MAILBOX_KHR || created.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR, "its present mode", std::to_string(created.presentMode) + " waits for no display");
   HWND window = overlay.GetWindow();
   uint32_t after = 0;
   for (int i = 0; i < 20; i++)
   {
      const uint32_t before = GetCounts().presents;
      presenter.Present();
      const LayerCounts counts = GetCounts();
      after += counts.presents == before + 2 && counts.last_width == uint32_t(GetClientSize(window).cx);
   }
   Report(after > 0, "its presents", std::to_string(after) + " right after 20 of the app's");
   Report(overlay.Get().blocks == (GetForegroundWindow() == window), "the app's input", overlay.Get().blocks ? "is the overlay's, whose window is in front" : "is the app's, whose overlay isn't in front");

   for (const SIZE size : {SIZE{470, 610}, SIZE{810, 500}})
   {
      RECT rect = {0, 0, size.cx, size.cy};
      AdjustWindowRectEx(&rect, DWORD(GetWindowLongPtrW(window, GWL_STYLE)), FALSE, DWORD(GetWindowLongPtrW(window, GWL_EXSTYLE)));
      SetWindowPos(window, nullptr, 0, 0, rect.right - rect.left, rect.bottom - rect.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
      presenter.Present(4);
      const PresentedImage image = CaptureOverlay(presenter, window);
      const SIZE now = GetClientSize(window);
      const std::string error = image.pixels ? FindOverlay(image) : "nothing is presented to it";
      Report(error.empty() && LONG(image.extent.width) == now.cx && LONG(image.extent.height) == now.cy, "its window with another size",
         error.empty() ? std::to_string(image.extent.width) + "x" + std::to_string(image.extent.height) + " in a window of " + std::to_string(now.cx) + "x" + std::to_string(now.cy) : error);
   }

   ShowWindow(window, SW_SHOWMINNOACTIVE);
   presenter.Present(4);
   const uint32_t minimized = GetCounts().presents;
   presenter.Present(4);
   Report(IsIconic(window) && GetCounts().presents == minimized + 4, "its minimized window", std::to_string(GetCounts().presents - minimized) + " presents in 4 of the app's");
   ShowWindow(window, SW_SHOWNOACTIVATE);
   CheckDetached(presenter, overlay, color, "the restored window");

   PostMessageW(window, WM_CLOSE, 0, 0);
   window = PresentUntil(presenter, overlay, false);
   Report(!window && !overlay.Get().open && overlay.Get().detach, "its close button", window ? "leaves the window" : "closes the overlay");
   Report(IsApps(presenter.Capture(), color), "the app's image without the overlay", "all of it the app's");
   overlay.set(true, 100.f);
   CheckDetached(presenter, overlay, color, "the overlay opened again");

   presenter.Create(GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height));
   CheckDetached(presenter, overlay, color, "the overlay after the app's swapchain was replaced");
   for (int i = 0; i < 2; i++)
   {
      overlay.detach(false);
      CheckAttached(presenter, overlay, color, "the overlay put back");
      overlay.detach(true);
      CheckDetached(presenter, overlay, color, "the overlay detached again");
   }
   // As high as the screen: Windows makes it smaller, for its title bar
   overlay.detach(false);
   CheckAttached(presenter, overlay, color, "the overlay put back before a high window");
   const int screen_height = GetSystemMetrics(SM_CYSCREEN);
   overlay.set_size(700, screen_height);
   overlay.detach(true);
   // Its new size is told while the app presents, after the overlay's frame was built
   layer.slow_presents(30);
   presenter.Present(8);
   layer.slow_presents(0);
   CheckDetached(presenter, overlay, color, "the overlay as high as the screen");
   window = overlay.GetWindow();
   Report(window && GetClientSize(window).cy < screen_height, "its high window", window ? std::to_string(GetClientSize(window).cy) + " of " + std::to_string(screen_height) : "isn't there");

   LayerCounts end = GetCounts();
   Report(end.dead_waits == start.dead_waits && end.dead_semaphores == start.dead_semaphores, "its waits", std::to_string(end.dead_waits + end.dead_semaphores - start.dead_waits - start.dead_semaphores) + " that nothing ends");
   Report(end.metadata <= start.metadata + 1, "its HDR metadata", "none but that of the app's new swapchain");

   // The window is left out of some presents, which then have no submit after them
   for (int i = 0; i < 60 && overlay.Get().detach; i++)
   {
      layer.refuse_submit_after_present();
      presenter.Present();
      layer.refuse_submit(0);
   }
   Report(GetCounts().refused_submits > end.refused_submits, "its submit after the app's present", std::to_string(GetCounts().refused_submits - end.refused_submits) + " were refused");
   CheckAttached(presenter, overlay, color, "the overlay after that");
   Report(!overlay.Get().detach, "the setting after that", overlay.Get().detach ? "is still on" : "is off");
   layer.refuse_surfaces(true);
   overlay.detach(true);
   presenter.Present(8);
   CheckAttached(presenter, overlay, color, "the overlay whose window the queue can't present to");
   Report(!overlay.Get().detach, "the setting then", overlay.Get().detach ? "is still on" : "is off");
   layer.refuse_surfaces(false);
   overlay.detach(true);
   CheckDetached(presenter, overlay, color, "the overlay detached after the errors");
   overlay.detach(false);
   CheckAttached(presenter, overlay, color, "the overlay put back at the end");
   end = GetCounts();
   Report(end.dead_waits == start.dead_waits && end.dead_semaphores == start.dead_semaphores, "the waits after the errors", std::to_string(end.dead_waits + end.dead_semaphores - start.dead_waits - start.dead_semaphores) + " that nothing ends");
   // Create's own is one
   Report(layer.count_idles() == idles + 1, "vkDeviceWaitIdle", std::to_string(layer.count_idles() - idles) + " times, the app's");
}

// The GPU takes longer than Luma waits for the overlay's, composition's and the queue transfers' work: nothing of it is destroyed before it's done, and no
// call of the app waits for ever. The overlay is open in its own window.
void CheckLongWork(Presenter& presenter, const OverlayControl& overlay, const Color& color)
{
   const auto hold = [&](bool holds) {
      const VkFence fences[] = {presenter.frames[0].done, presenter.frames[1].done};
      layer.hold(holds, fences, 2);
   };
   const LayerCounts start = GetCounts();
   uint32_t waits = start.held_waits;
   const auto report = [&](const std::string& name) {
      const LayerCounts now = GetCounts();
      const bool waited = std::exchange(waits, now.held_waits) != now.held_waits;
      Report(waited && now.held_destroys == start.held_destroys && now.endless_waits == start.endless_waits, name,
         std::to_string(now.held_destroys - start.held_destroys) + " objects were destroyed, " + std::to_string(now.endless_waits - start.endless_waits) + " waits had no end" + (waited ? "" : ", none was held"));
   };
   const auto create = [&] { presenter.Create(GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height)); };

   hold(true);
   overlay.detach(false);
   presenter.Present(2);
   report("the overlay put back during long work");
   const VkSwapchainKHR replaced = presenter.handle;
   create();
   presenter.Present(2);
   report("a swapchain replaced during long work");
   Report(layer.has_swapchain(replaced), "that swapchain", layer.has_swapchain(replaced) ? "stays" : "is gone");
   hold(false);
   presenter.Present();
   Report(!layer.has_swapchain(replaced), "that swapchain after the work", layer.has_swapchain(replaced) ? "is still there" : "is gone");
   CheckAttached(presenter, overlay, color, "the overlay after long work");

   hold(true);
   const VkSwapchainKHR destroyed = presenter.handle;
   presenter.Destroy();
   report("a swapchain destroyed during long work");
   create(); // Its window has to be free
   presenter.Present(2);
   hold(false);
   presenter.Present();
   Report(!layer.has_swapchain(destroyed), "the window's next swapchain", "took the place of the one that stayed");
   CheckAttached(presenter, overlay, color, "the overlay on it");

   // ImGui's upload of its font
   presenter.Destroy();
   create();
   hold(true);
   waits = GetCounts().held_waits;
   presenter.Present(2);
   report("the overlay's textures during long work");
   hold(false);
   CheckAttached(presenter, overlay, color, "the overlay after its textures");
}

// ---- The surface run ----

// The test's module (Main.cpp)
struct Module
{
   bool (*fake_display)() = nullptr;
   bool (*is_hdr)() = nullptr;
   bool (*set)(const char* key, const char* text) = nullptr;
   void (*edit)(SwapchainEdit edit) = nullptr;
   void (*get_output)(OutputState* state) = nullptr;
   void (*record_passes)() = nullptr;
   uint32_t (*count_upgraded)() = nullptr;
   void (*set_game_hdr)(bool hdr) = nullptr;
   bool (*wants_hdr10_plus)() = nullptr;
   void (*reload_shaders)() = nullptr;
   bool (*has_jobs)() = nullptr;
   void (*use_queue)(VkQueue queue, PresentLayerSetQueueUser set_user) = nullptr;
   TraceFunction trace = nullptr;
};

struct SurfaceLayer
{
   PresentLayerGetCreatedChain get_chain = nullptr;
   PresentLayerSetFormats set_formats = nullptr;
   PresentLayerSetReused set_reused = nullptr;
   PresentLayerCountExclusive count_exclusive = nullptr;
   PresentLayerLoseDevice lose_device = nullptr;
   PresentLayerSetFaultAddress set_fault_address = nullptr;
   PresentLayerSetQueueUser set_queue_user = nullptr;
};

Module module;
SurfaceLayer surface_layer;

void Set(const char* key, const char* text)
{
   if (!module.set(key, text))
      Fail(key, 0);
}

VkSwapchainCreateInfoKHR GetCreated()
{
   VkSwapchainCreateInfoKHR created = {};
   layer.get_created(&created);
   return created;
}

CreatedChain GetCreatedChain()
{
   CreatedChain chain;
   surface_layer.get_chain(&chain);
   return chain;
}

OutputState GetOutput()
{
   OutputState output;
   module.get_output(&output);
   return output;
}

bool IsHdr(VkColorSpaceKHR color_space)
{
   return color_space != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
}

// What the app sees of the surface, through both functions
void CheckFormats(VkSurfaceKHR surface, bool has_hdr, const std::string& name)
{
   const auto get2 = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceFormats2KHR>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceSurfaceFormats2KHR"));
   const VkPhysicalDeviceSurfaceInfo2KHR info = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, .surface = surface};
   uint32_t count = 0, count2 = 0;
   vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &count, nullptr);
   std::vector<VkSurfaceFormatKHR> formats(count);
   vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &count, formats.data());
   const auto is_hdr = [](const VkSurfaceFormatKHR& format) { return IsHdr(format.colorSpace); };
   Report(count > 0 && count == formats.size() && std::ranges::any_of(formats, is_hdr) == has_hdr, name, std::to_string(std::ranges::count_if(formats, is_hdr)) + " of " + std::to_string(count) + " formats are HDR");
   if (!get2)
      Fail("vkGetPhysicalDeviceSurfaceFormats2KHR", 0);
   get2(physical_device, &info, &count2, nullptr);
   std::vector<VkSurfaceFormat2KHR> formats2(count2, {.sType = VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR});
   get2(physical_device, &info, &count2, formats2.data());
   Report(count2 == count && std::ranges::equal(formats, formats2, [](const VkSurfaceFormatKHR& a, const VkSurfaceFormat2KHR& b) { return a.format == b.surfaceFormat.format && a.colorSpace == b.surfaceFormat.colorSpace; }),
      name + ", the newer function", std::to_string(count2));
}

// Of the driver, the app didn't ask for it
bool HasExtension(const char* name)
{
   uint32_t count = 0;
   vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, nullptr);
   std::vector<VkExtensionProperties> extensions(count);
   vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, extensions.data());
   return std::ranges::any_of(extensions, [name](const VkExtensionProperties& extension) { return strcmp(extension.extensionName, name) == 0; });
}

bool HasFormat(VkSurfaceKHR surface, VkColorSpaceKHR color_space)
{
   uint32_t count = 0;
   vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &count, nullptr);
   std::vector<VkSurfaceFormatKHR> formats(count);
   vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &count, formats.data());
   return std::ranges::contains(formats, color_space, &VkSurfaceFormatKHR::colorSpace);
}

// The app picks another output while it presents: one present tells it to make its swapchain again
void SwitchOutput(Presenter& presenter, const char* output, VkFormat format, VkColorSpaceKHR color_space)
{
   const std::string name = std::string("the switch to ") + output;
   Set("Luma.Display.OutputMode", output);
   const VkResult first = presenter.TryPresent(), told = presenter.presented, second = presenter.TryPresent();
   Report(first == VK_ERROR_OUT_OF_DATE_KHR && told == first && second == VK_SUCCESS, name, "the presents return " + std::to_string(first) + " (" + std::to_string(told) + " in pResults), " + std::to_string(second));
   presenter.Create(GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height));
   const VkSwapchainCreateInfoKHR created = GetCreated();
   presenter.width = created.imageExtent.width;
   Report(created.imageColorSpace == color_space && (format == VK_FORMAT_UNDEFINED || created.imageFormat == format), name + ", the next swapchain", "format " + std::to_string(created.imageFormat) + ", color space " + std::to_string(created.imageColorSpace));
   const VkResult third = presenter.TryPresent();
   Report(third == VK_SUCCESS, name + ", its presents", std::to_string(third));
}

void CheckExclusive(Presenter& presenter, HWND window)
{
   VkSurfaceFullScreenExclusiveWin32InfoEXT monitor = {.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT, .hmonitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)};
   VkSurfaceFullScreenExclusiveInfoEXT exclusive = {.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT, .pNext = &monitor, .fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_APPLICATION_CONTROLLED_EXT};
   const auto acquire = reinterpret_cast<PFN_vkAcquireFullScreenExclusiveModeEXT>(GetDeviceFunction("vkAcquireFullScreenExclusiveModeEXT"));
   const auto release = reinterpret_cast<PFN_vkReleaseFullScreenExclusiveModeEXT>(GetDeviceFunction("vkReleaseFullScreenExclusiveModeEXT"));

   struct Case
   {
      const char* name;
      const char* setting;
      SwapchainEdit edit;
      bool passed;
   };

   for (const Case& entry : {Case{"exclusive fullscreen as a borderless window", "Borderless", SwapchainEdit::None, false}, Case{"exclusive fullscreen", "Exclusive", SwapchainEdit::None, true}, Case{"exclusive fullscreen the mod doesn't want", "Exclusive", SwapchainEdit::Windowed, false}})
   {
      Set("Luma.Swapchain.Fullscreen", entry.setting);
      module.edit(entry.edit);
      VkSwapchainCreateInfoKHR info = GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height);
      info.pNext = &exclusive;
      presenter.Create(info);
      const bool asked = GetCreatedChain().exclusive != VK_FULL_SCREEN_EXCLUSIVE_DEFAULT_EXT;
      const uint32_t before = surface_layer.count_exclusive();
      const VkResult acquired = acquire(device, presenter.handle), released = release(device, presenter.handle);
      const uint32_t calls = surface_layer.count_exclusive() - before;
      presenter.Present(2);
      const OutputState output = GetOutput();
      Report(asked == entry.passed && calls == (entry.passed ? 1u : 0u) && acquired == VK_SUCCESS && released == VK_SUCCESS, entry.name, asked ? "is the driver's" : "isn't asked of the driver");
      Report(output.game_fullscreen != entry.passed, std::string(entry.name) + ", luma_status", output.game_fullscreen ? "says it's replaced" : "says it isn't");
   }
   module.edit(SwapchainEdit::None);
}

// A window of another thread, which waits for the one that makes the swapchain, as DXVK's does
void CheckWindowThread(uint32_t family)
{
   std::promise<HWND> made;
   std::promise<void> created;
   bool in_time = false, borderless = false;
   std::thread owner([&] {
      RECT rect = {0, 0, LONG(EXTENT.width), LONG(EXTENT.height)};
      AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
      const HWND window = CreateWindowExW(0, L"STATIC", L"Window thread", WS_OVERLAPPEDWINDOW, 0, 0, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, nullptr, nullptr);
      made.set_value(window);
      in_time = created.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready;
      for (int i = 0; i < 200 && !borderless; i++)
      {
         PumpMessages();
         Sleep(10);
         borderless = (GetWindowLongPtrW(window, GWL_STYLE) & (WS_POPUP | WS_CAPTION)) == LONG_PTR(WS_POPUP);
      }
   });
   const HWND window = made.get_future().get();
   const VkSurfaceKHR surface = CreateSurface(window, family);
   Presenter presenter(surface, family);
   presenter.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
   created.set_value();
   owner.join(); // Its window goes with it
   presenter.Destroy();
   vkDestroySurfaceKHR(instance, surface, nullptr);
   Report(in_time && borderless, "a window whose thread waits for the swapchain", in_time ? "becomes borderless" : "hangs it");
}

// A mode no display has: Windows refuses what gets to it, and the PC's stays
void CheckDisplayMode(Presenter& presenter, HWND window)
{
   DEVMODEA mode = {.dmSize = sizeof(DEVMODEA), .dmFields = DM_PELSWIDTH | DM_PELSHEIGHT, .dmPelsWidth = 1234, .dmPelsHeight = 777};
   DEVMODEW wide = {.dmSize = sizeof(DEVMODEW), .dmFields = DM_PELSWIDTH | DM_PELSHEIGHT, .dmPelsWidth = 1234, .dmPelsHeight = 777};
   Set("Luma.Swapchain.Fullscreen", "Exclusive");
   const LONG passed = ChangeDisplaySettingsExA(nullptr, &mode, nullptr, CDS_FULLSCREEN, nullptr);
   Set("Luma.Swapchain.Fullscreen", "Borderless");
   const LONG tested = ChangeDisplaySettingsExA(nullptr, &mode, nullptr, CDS_TEST, nullptr);
   const LONG kept[] = {ChangeDisplaySettingsA(&mode, CDS_FULLSCREEN), ChangeDisplaySettingsW(&wide, CDS_FULLSCREEN), ChangeDisplaySettingsExA(nullptr, &mode, nullptr, CDS_FULLSCREEN, nullptr), ChangeDisplaySettingsExW(nullptr, &wide, nullptr, CDS_FULLSCREEN, nullptr)};
   Report(passed != DISP_CHANGE_SUCCESSFUL && tested != DISP_CHANGE_SUCCESSFUL, "a display mode with exclusive fullscreen, and a test of one", "Windows answers");
   Report(std::ranges::all_of(kept, [](LONG result) { return result == DISP_CHANGE_SUCCESSFUL; }), "a display mode with a borderless window", "isn't asked of Windows");
   SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
   presenter.Create(GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height));
   presenter.Present(4);
   MONITORINFO monitor = {.cbSize = sizeof(monitor)};
   GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
   RECT rect = {};
   GetWindowRect(window, &rect);
   Report(rect.left == monitor.rcMonitor.left + (monitor.rcMonitor.right - monitor.rcMonitor.left - LONG(EXTENT.width)) / 2 && GetOutput().game_fullscreen, "the window for that mode", "is at " + std::to_string(rect.left) + ", " + std::to_string(rect.top));
   ChangeDisplaySettingsExA(nullptr, nullptr, nullptr, CDS_TEST, nullptr);
   Report(GetOutput().game_fullscreen, "a test of the desktop's mode", "changes nothing");
   // The newer way is Windows' alone: Luma keeps no mode that is set with it. Only a validation, of what Windows has already.
   const LONG validated = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_VALIDATE | SDC_USE_DATABASE_CURRENT);
   Report(validated == ERROR_SUCCESS && GetOutput().game_fullscreen, "SetDisplayConfig's validation", "Windows answers " + std::to_string(validated));
   // The mode that is set already: it changes nothing on the PC, but goes through all of Windows' and the driver's part
   UINT32 path_count = 0, mode_count = 0;
   GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count);
   std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
   std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
   LONG applied = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr);
   if (applied == ERROR_SUCCESS)
      applied = SetDisplayConfig(path_count, paths.data(), mode_count, modes.data(), SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
   uint32_t recreated = 0;
   for (int i = 0; i < 20; i++)
   {
      if (presenter.TryPresent() == VK_SUCCESS)
         continue;
      presenter.Create(GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height));
      recreated++;
   }
   Report(applied == ERROR_SUCCESS && GetOutput().game_fullscreen && recreated < 3 && presenter.TryPresent() == VK_SUCCESS, "SetDisplayConfig with what is set", "Windows answers " + std::to_string(applied) + ", " + std::to_string(recreated) + " new swapchains");
}

std::string ReadText(const std::filesystem::path& path)
{
   std::ifstream file(path, std::ios::binary);
   return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// Composition's shader as a mod can bring its own: with a constant buffer the module registered (Main.cpp), then with one that nobody did
void CheckCompositionShader(Presenter& presenter)
{
   wchar_t exe[MAX_PATH] = {};
   GetModuleFileNameW(nullptr, exe, MAX_PATH);
   const std::filesystem::path luma = std::filesystem::path(exe).parent_path() / "Luma", path = luma / "Shaders/Core/Luma_DisplayComposition.ps_5_0.hlsl";
   const std::string original = ReadText(path);
   if (original.empty())
      Fail("composition's shader isn't in the run's folder", 0);
   const auto load = [&](const std::string& code) {
      std::ofstream(path, std::ios::binary | std::ios::trunc) << code;
      module.reload_shaders();
   };
   const auto wait_for = [&](const std::function<bool()>& is_there) {
      const ULONGLONG start = GetTickCount64();
      while (!is_there())
      {
         if (GetTickCount64() - start > 60'000)
            return false;
         presenter.Present();
      }
      return true;
   };
   const Color before = presenter.GetColor();
   const int scale = GetCreated().imageFormat == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? 1023 : 255;
   const Color wanted = {int(std::lround(0.5 * scale)), int(std::lround(0.25 * scale)), int(std::lround(0.75 * scale))}; // TEST_COMPOSITION
   // The first one's build has read its file, and lasts until the next present: the second request comes during it
   load("float4 main() : SV_Target0 { return float4(1, 0, 0, 1); }\n");
   const ULONGLONG start = GetTickCount64();
   while (module.has_jobs() && GetTickCount64() - start < 60'000)
      Sleep(1);
   const Color second = {0, 0, scale};
   load("float4 main() : SV_Target0 { return float4(0, 0, 1, 1); }\n");
   const bool is_second = wait_for([&] { return IsNear(presenter.GetColor(), second, 1); });
   Report(is_second, "composition's shader changed again while it compiles", ToString(presenter.GetColor()) + ", the second is " + ToString(second));
   load("cbuffer TestComposition : register(b20, space7) { float4 color; }\nfloat4 main() : SV_Target0 { return color; }\n");
   const bool shows = wait_for([&] { return IsNear(presenter.GetColor(), wanted, 1); });
   Report(shows, "composition with a constant buffer of the mod's", ToString(presenter.GetColor()) + ", the mod wrote " + ToString(wanted));
   load("cbuffer Nobodys : register(b21, space7) { float4 color; }\nfloat4 main() : SV_Target0 { return color; }\n");
   const std::string refusal = "it reads \"Nobodys\", which isn't one of the registered constant buffers";
   const bool refused = wait_for([&] { return ReadText(luma / "Luma.log").contains(refusal); });
   presenter.Present(4);
   const std::string log = ReadText(luma / "Luma.log");
   const size_t first = log.find(refusal);
   Report(refused && first != std::string::npos && log.find(refusal, first + 1) == std::string::npos, "composition with one that nobody registered", refused ? "is refused, the log says so" : "isn't refused");
   Report(IsNear(presenter.GetColor(), wanted, 1), "the image after it", ToString(presenter.GetColor()) + ", the last shader's " + ToString(wanted));
   load(original);
   const bool back = wait_for([&] { return presenter.GetColor() == before; });
   Report(back, "composition's own shader again", ToString(presenter.GetColor()) + ", before " + ToString(before));
}

void CheckTrace(Presenter& presenter, const char* name, uint32_t compositions, const std::function<void()>& inside = nullptr)
{
   const std::string error = CheckTracedFrame(module.trace, [&] { presenter.Present(); }, compositions, inside);
   Report(error.empty(), name, error.empty() ? "ends once, with " + std::to_string(compositions) + " compositions" : error);
}

// The window's size changes while a frame is captured
void CheckTracedResize(Presenter& presenter, HWND window)
{
   const auto resize = [&](VkExtent2D size) {
      SetWindowPos(window, nullptr, 0, 0, int(size.width), int(size.height), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
      RECT client = {};
      GetClientRect(window, &client);
      presenter.Create(GetSwapchainInfo(presenter.surface, uint32_t(client.right), uint32_t(client.bottom)));
   };
   RECT rect = {};
   GetWindowRect(window, &rect);
   const VkExtent2D size = {uint32_t(rect.right - rect.left), uint32_t(rect.bottom - rect.top)};
   CheckTrace(presenter, "a captured frame with a resize in it", 1, [&] { resize({size.width - 64, size.height - 32}); });
   resize(size);
}

// The game's own HDR option, on an HDR10 swapchain. And HDR10+ Gaming, a mode of the monitor: with Luma's HDR image alone, until the last swapchain is gone.
void CheckGameHdr(Presenter& presenter)
{
   const auto report = [&](const std::string& name, bool hdr) {
      const Color color = presenter.GetColor(), wanted = GetComposed(true, hdr ? 203. : 80.);
      const OutputState output = GetOutput();
      Report(IsNear(color, wanted, 2), name + ", the image", ToString(color) + ", as calculated " + ToString(wanted));
      Report(output.display_mode == (hdr ? 1u : 0u) && output.paper_white_nits == (hdr ? 203.f : 80.f), name + ", the shaders' settings", "display mode " + std::to_string(output.display_mode) + ", " + std::to_string(output.paper_white_nits) + " nits");
      Report(module.wants_hdr10_plus() == hdr, name + ", HDR10+ Gaming", module.wants_hdr10_plus() ? "is wanted" : "isn't wanted");
   };
   report("the game's HDR", true);
   module.set_game_hdr(false); // Of this very present
   report("the game's HDR turned off", false);
   module.set_game_hdr(true);
   report("the game's HDR turned on", true);
   presenter.Create(GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height));
   Report(module.wants_hdr10_plus(), "HDR10+ Gaming after a swapchain was replaced", module.wants_hdr10_plus() ? "is still wanted" : "isn't wanted");
   presenter.Destroy();
   Report(!module.wants_hdr10_plus(), "HDR10+ Gaming without a swapchain", module.wants_hdr10_plus() ? "is still wanted" : "isn't wanted");
   presenter.Create(GetSwapchainInfo(presenter.surface, EXTENT.width, EXTENT.height));
   Report(module.wants_hdr10_plus(), "HDR10+ Gaming with the next one", module.wants_hdr10_plus() ? "is wanted" : "isn't wanted");
}

template <typename Handle>
void Name(VkObjectType type, Handle handle, const char* name)
{
   static const auto set_name = reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(GetDeviceFunction("vkSetDebugUtilsObjectNameEXT"));
   if (!set_name)
      Fail("vkSetDebugUtilsObjectNameEXT", 0);
   const VkDebugUtilsObjectNameInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT, .objectType = type, .objectHandle = uint64_t(handle), .pObjectName = name};
   Check(set_name(device, &info), "vkSetDebugUtilsObjectNameEXT");
}

VkDeviceAddress bound_address = 0; // The last one the driver told of

VkBool32 VKAPI_CALL OnAddress(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   for (auto* structure = static_cast<const VkBaseInStructure*>(data->pNext); structure; structure = structure->pNext)
   {
      if (structure->sType != VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT)
         continue;
      const auto& binding = *reinterpret_cast<const VkDeviceAddressBindingCallbackDataEXT*>(structure);
      if (binding.bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT)
         bound_address = binding.baseAddress;
   }
   return VK_FALSE;
}

// The address of a buffer that is gone, 0 when nothing tells it. Luma turned the extension on, and what else `with_address` takes: AMD's driver tells
// of no buffer.
VkDeviceAddress FreeBuffer(bool with_address)
{
   const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
   const auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
   if (!create || !destroy)
      return 0; // A 32 bit app without validation
   constexpr VkDebugUtilsMessengerCreateInfoEXT MESSENGER = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
      .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
         VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
      .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT,
      .pfnUserCallback = &OnAddress};
   VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
   Check(create(instance, &MESSENGER, nullptr, &messenger), "vkCreateDebugUtilsMessengerEXT");
   constexpr VkBufferCreateInfo INFO = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 32 << 20, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
   VkBuffer buffer = VK_NULL_HANDLE;
   Check(vkCreateBuffer(device, &INFO, nullptr, &buffer), "vkCreateBuffer");
   Name(VK_OBJECT_TYPE_BUFFER, buffer, "Gone buffer");
   VkMemoryRequirements requirements = {};
   vkGetBufferMemoryRequirements(device, buffer, &requirements);
   uint32_t type = 0;
   while (!(requirements.memoryTypeBits & 1u << type))
      type++;
   const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = type};
   VkDeviceMemory memory = VK_NULL_HANDLE;
   Check(vkAllocateMemory(device, &allocate, nullptr, &memory), "vkAllocateMemory");
   Name(VK_OBJECT_TYPE_DEVICE_MEMORY, memory, "Gone memory");
   Check(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
   if (bound_address == 0 && with_address)
   {
      const VkBufferDeviceAddressInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer};
      bound_address = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(GetDeviceFunction("vkGetBufferDeviceAddress"))(device, &info);
   }
   vkDestroyBuffer(device, buffer, nullptr);
   vkFreeMemory(device, memory, nullptr);
   destroy(instance, messenger, nullptr);
   return bound_address;
}

// While a command buffer waits for the CPU: the report has to say that the GPU isn't in it yet
void CheckLostDevice(Presenter& main, bool has_validation)
{
   module.record_passes();
   main.Present(); // With composition's
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
   constexpr VkSemaphoreTypeCreateInfo TIMELINE = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
   constexpr uint64_t OPEN = 1;
   constexpr VkPipelineStageFlags STAGE = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   const VkSemaphore gate = CreateSemaphoreObject(&TIMELINE);
   const VkCommandBuffer commands = AllocateCommands(CreateCommandPool(FindGraphicsFamily()));
   Name(VK_OBJECT_TYPE_COMMAND_BUFFER, commands, "Gated");
   const Buffer filled = CreateBuffer(64, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   const VkPipeline pipeline = CreateComputePipeline(CreatePipelineLayout({}), LoadShader("EmptyCS"), "EmptyCS");
   Begin(commands);
   vkCmdFillBuffer(commands, filled.buffer, 0, 32, 1);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
   vkCmdDispatch(commands, 1, 1, 1);
   vkCmdFillBuffer(commands, filled.buffer, 32, 32, 1);
   End(commands);
   const VkTimelineSemaphoreSubmitInfo values = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &OPEN};
   const VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &values, .waitSemaphoreCount = 1, .pWaitSemaphores = &gate, .pWaitDstStageMask = &STAGE, .commandBufferCount = 1, .pCommandBuffers = &commands};
   if (const VkDeviceAddress address = FreeBuffer(!has_validation))
      surface_layer.set_fault_address(address);
   Check(vkQueueSubmit(main.queue, 1, &submit, VK_NULL_HANDLE), "vkQueueSubmit");
   surface_layer.lose_device(false);
   Report(vkWaitForFences(device, 1, &main.frames[0].done, VK_TRUE, 0) == VK_ERROR_DEVICE_LOST && vkWaitForFences(device, 1, &main.frames[0].done, VK_TRUE, 0) == VK_ERROR_DEVICE_LOST, "a lost device", "is the app's to handle");
   const VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = gate, .value = OPEN};
   Check(reinterpret_cast<PFN_vkSignalSemaphore>(GetDeviceFunction("vkSignalSemaphore"))(device, &signal), "vkSignalSemaphore");
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle"); // Luma waits for a queue with a fence, which the layer's loss ends at once
}

void CheckSurface(Presenter& main, HWND window)
{
   surface_layer.set_formats(SurfaceFormats::Hdr);
   CheckFormats(main.surface, true, "the surface");
   const bool has_scrgb = HasFormat(main.surface, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT);
   Set("Luma.Display.SpoofSdrDisplay", "1");
   CheckFormats(main.surface, false, "the surface of an SDR display");

   // Development.Swapchain.Scale, from the app's start
   const auto create = [&](SwapchainEdit edit = SwapchainEdit::None, VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR) {
      module.edit(edit);
      VkSwapchainCreateInfoKHR info = GetSwapchainInfo(main.surface, EXTENT.width, EXTENT.height);
      info.presentMode = mode;
      main.Create(info);
      module.edit(SwapchainEdit::None);
      const VkSwapchainCreateInfoKHR created = GetCreated();
      main.width = created.imageExtent.width;
      return created;
   };
   VkSwapchainCreateInfoKHR created = create();
   const bool scales = HasExtension(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME); // AMD's driver doesn't: the swapchain keeps the app's size
   const VkExtent2D scaled = scales ? VkExtent2D{EXTENT.width * 3 / 2, EXTENT.height * 3 / 2} : VkExtent2D{EXTENT.width, EXTENT.height};
   Report(created.imageExtent.width == scaled.width && created.imageExtent.height == scaled.height && GetCreatedChain().scaling == (scales ? VK_PRESENT_SCALING_STRETCH_BIT_EXT : 0u), scales ? "a swapchain with a scale of 1.5" : "a swapchain with a scale the driver doesn't have",
      std::to_string(created.imageExtent.width) + "x" + std::to_string(created.imageExtent.height));
   const Color color = main.GetColor();
   const PresentedImage image = CaptureWithoutToast(main, color);
   Report(IsNear(color, GetComposed(false), 1) && image.extent.width == created.imageExtent.width && IsApps(image, color), "its image", ToString(color) + " all over");
   const OutputState output = GetOutput();
   Report(output.game_width == EXTENT.width && output.real_width == created.imageExtent.width && output.borderless, "its size in luma_status", std::to_string(output.game_width) + " as " + std::to_string(output.real_width));
   Set("Development.Swapchain.Scale", "1");
   created = create();
   Report(created.imageExtent.width == EXTENT.width && GetCreatedChain().scaling == 0, "without the scale", std::to_string(created.imageExtent.width) + " wide");

   // Live, on a display whose HDR is off. The surface's formats are spoofed for the app alone.
   SwitchOutput(main, "HDR10", VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT);
   Report(module.is_hdr(), "the display's HDR", module.is_hdr() ? "was turned on" : "is off");
   Report(IsNear(main.GetColor(), GetComposed(true), 2), "the HDR10 image", ToString(main.GetColor()) + ", as calculated " + ToString(GetComposed(true)));
   CheckGameHdr(main);
   if (has_scrgb)
      SwitchOutput(main, "scRGB", VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT);
   else
   {
      Set("Luma.Display.OutputMode", "scRGB");
      Report(main.TryPresent() == VK_SUCCESS && main.TryPresent() == VK_SUCCESS && IsNear(main.GetColor(), GetComposed(true), 2), "scRGB on a surface without it", "stays HDR10");
   }
   SwitchOutput(main, "SDR", VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
   Report(IsNear(main.GetColor(), GetComposed(false), 1), "the SDR image", ToString(main.GetColor()));
   surface_layer.set_formats(SurfaceFormats::Sdr);
   Set("Luma.Display.OutputMode", "HDR10");
   Report(main.TryPresent() == VK_SUCCESS && main.TryPresent() == VK_SUCCESS, "HDR10 on a surface without it", "asks for nothing");
   Set("Luma.Display.OutputMode", "SDR");
   main.Present(2);
   surface_layer.set_formats(SurfaceFormats::Hdr);
   // An app that goes on presenting to the swapchain it has
   Set("Luma.Display.OutputMode", "HDR10");
   uint32_t asked = 0;
   for (int i = 0; i < 8; i++)
      asked += main.TryPresent() == VK_ERROR_OUT_OF_DATE_KHR;
   Set("Luma.Display.OutputMode", "SDR");
   Report(asked == 1 && main.TryPresent() == VK_SUCCESS && IsNear(main.GetColor(), GetComposed(false), 1), "an app that doesn't answer", "is asked " + std::to_string(asked) + " times in 8 presents");

   // The mod's on_create_swapchain
   created = create(SwapchainEdit::Tearing);
   Report(created.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR, "tearing the mod wants", "present mode " + std::to_string(created.presentMode));
   created = create(SwapchainEdit::NoTearing, VK_PRESENT_MODE_IMMEDIATE_KHR);
   Report(created.presentMode == VK_PRESENT_MODE_MAILBOX_KHR || created.presentMode == VK_PRESENT_MODE_FIFO_KHR, "tearing the mod doesn't want", "present mode " + std::to_string(created.presentMode));
   created = create(SwapchainEdit::Refused);
   Report(created.imageFormat == VK_FORMAT_B8G8R8A8_UNORM && created.presentMode == VK_PRESENT_MODE_FIFO_KHR && GetCreatedChain().exclusive == VK_FULL_SCREEN_EXCLUSIVE_DEFAULT_EXT, "what the mod can't have", "leaves the swapchain as it was");
   main.Present(2);
   CheckExclusive(main, window);
   CheckDisplayMode(main, window);
   CheckWindowThread(FindGraphicsFamily());

   CheckLostDevice(main, sizeof(void*) == 8); // The SDK has no 32 bit validation layer
}

// Without validation, which gives the app and Luma handles of its own and keeps the objects' addresses from the report
void CheckDriversHandles(Presenter& main)
{
   VkSwapchainCreateInfoKHR info = GetSwapchainInfo(main.surface, EXTENT.width, EXTENT.height);
   main.Create(info);
   info.oldSwapchain = main.handle;
   main.handle = CreateSwapchain(info);
   main.images = GetSwapchainImages(main.handle);
   surface_layer.set_reused(info.oldSwapchain, main.images.data(), uint32_t(main.images.size()));
   vkDestroySwapchainKHR(device, info.oldSwapchain, nullptr);
   const uint32_t upgraded = module.count_upgraded();
   Report(upgraded == main.images.size(), "a swapchain whose images have the handles of the one before it", "Luma knows " + std::to_string(upgraded) + " of its " + std::to_string(main.images.size()) + " images");
   main.Present(4);
   CheckLostDevice(main, false);
}

// The overlay's window beside a library that takes turns with it on the queue
void CheckQueueTurns(Presenter& presenter, const OverlayControl& overlay)
{
   overlay.detach(true);
   const HWND window = PresentUntil(presenter, overlay, true);
   module.use_queue(presenter.queue, surface_layer.set_queue_user);
   const LayerCounts before = GetCounts();
   presenter.Present(200);
   const LayerCounts after = GetCounts();
   module.use_queue(VK_NULL_HANDLE, nullptr);
   const uint32_t drawn = after.presents - before.presents - 200, overlaps = after.overlaps - before.overlaps;
   Report(window && drawn > 20 && overlaps == 0, "the detached overlay beside a library that uses the queue", std::to_string(overlaps) + " submits while the library had it, in " + std::to_string(drawn) + " presents of the overlay's");
   overlay.detach(false);
   PresentUntil(presenter, overlay, false);
}

// ---- The ReShade runs ----

constexpr VkExtent2D OVERLAY = {200, 200}; // In the left half

Color GetAt(const PresentedImage& image, uint32_t x, uint32_t y)
{
   return GetTexel(image, y * image.extent.width + x);
}

// The effect makes the left half white. The real one compiles it first, and has its own text at the top for a while.
void CheckEffect(Presenter& presenter, bool hdr, const std::string& name)
{
   const int code = hdr ? 1023 : 255;
   const Color white = {code, code, code};
   PresentedImage image = presenter.Capture();
   for (const ULONGLONG end = GetTickCount64() + 30'000; GetTickCount64() < end && !(IsNear(GetAt(image, 20, 340), white, 1) && IsNear(GetAt(image, 620, 340), GetComposed(hdr), 2));)
      image = presenter.Capture();
   const Color left = GetAt(image, 20, 340), right = GetAt(image, 620, 340);
   Report(IsNear(left, white, 1), name + ", ReShade's effect", ToString(left));
   Report(IsNear(right, GetComposed(hdr), 2), name + ", the image beside it", ToString(right) + ", as calculated " + ToString(GetComposed(hdr)));
}

// How many texels where the overlay is aren't the effect's
uint32_t CountOverlay(const PresentedImage& image, bool hdr)
{
   uint32_t count = 0;
   for (uint32_t y = 0; y < OVERLAY.height; y++)
   {
      for (uint32_t x = 0; x < OVERLAY.width; x++)
         count += std::ranges::max(GetAt(image, x, y)) < (hdr ? 900 : 200);
   }
   return count;
}

bool __cdecl InterceptDispatch(void*, uint32_t x, uint32_t, uint32_t)
{
   return x == 2;
}

// The real ReShade's own: it asks for a buffer's private data as an image's when it destroys one, and has a semaphore per frame, not per image, for a present to wait for
VkBool32 VKAPI_CALL OnReShadeMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT types, const VkDebugUtilsMessengerCallbackDataEXT* data, void* user)
{
   if (const std::string_view id = data->pMessageIdName ? data->pMessageIdName : ""; id.contains("vkGetPrivateData-objectHandle-09498") || id.contains("vkQueueSubmit-pSignalSemaphores-00067"))
      return VK_FALSE;
   return OnMessage(severity, types, data, user);
}

void CheckReShade(Presenter& main, VkSurfaceKHR surface, uint32_t compute_family, const OverlayControl& overlay)
{
   const HMODULE reshade = GetModuleHandleW(L"ReShade64.dll");
   Report(reshade != nullptr, "ReShade", reshade ? "is loaded" : "isn't loaded");
   if (!reshade)
      return;
   const auto get_seen = reinterpret_cast<ReShadeLayerGetSeen>(GetProcAddress(reshade, "GetSeen"));
   const auto open_reshade = reinterpret_cast<ReShadeLayerOpenOverlay>(GetProcAddress(reshade, "OpenOverlay"));
   const auto check_seen = [&](bool hdr, const std::string& name) {
      ReShadeSeen seen;
      if (!get_seen)
         return;
      get_seen(&seen);
      const PresentedImage texel = {.format = seen.format, .pixels = &seen.texel};
      Report(seen.color_space == (hdr ? VK_COLOR_SPACE_HDR10_ST2084_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) && seen.format == (hdr ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_B8G8R8A8_UNORM),
         name + ", the swapchain ReShade sees", "format " + std::to_string(seen.format) + ", color space " + std::to_string(seen.color_space));
      Report(IsNear(GetTexel(texel, 0), GetComposed(hdr), 2), name + ", the image ReShade sees", ToString(GetTexel(texel, 0)));
   };
   // The app as an add-on, which does the app's second dispatch
   const auto add = reinterpret_cast<bool(__cdecl*)(void*, uint32_t)>(GetProcAddress(reshade, "ReShadeRegisterAddon"));
   const auto add_event = reinterpret_cast<void(__cdecl*)(uint32_t, void*)>(GetProcAddress(reshade, "ReShadeRegisterEvent"));
   if (!add || !add_event || !add(GetModuleHandleW(nullptr), 20))
      Fail("the app isn't an add-on of this ReShade", 0);
   add_event(54, reinterpret_cast<void*>(&InterceptDispatch));

   overlay.set_size(int(OVERLAY.width), int(OVERLAY.height));
   main.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
   CheckEffect(main, true, "HDR10");
   check_seen(true, "HDR10");
   if (get_seen)
   {
      ReShadeSeen seen;
      get_seen(&seen);
      Report(seen.instances == 2 && seen.early_addons == 2, "Luma's bridge", "is there before the add-ons of " + std::to_string(seen.early_addons) + " of " + std::to_string(seen.instances) + " instances");
   }
   const uint32_t closed = CountOverlay(main.Capture(), true);
   overlay.set(true, 100.f);
   main.Present(8);
   const uint32_t open = CountOverlay(main.Capture(), true);
   Report((closed == 0 || !get_seen) && open > OVERLAY.width * OVERLAY.height / 2, "Luma's overlay", std::to_string(open) + " texels are on top of the effect, " + std::to_string(closed) + " before");
   if (open_reshade)
   {
      const bool refused = !open_reshade(true);
      overlay.set(false, 100.f);
      const bool opened = open_reshade(true);
      overlay.set(true, 100.f);
      const bool kept_closed = !overlay.Get().open;
      open_reshade(false);
      overlay.set(true, 100.f);
      Report(refused && opened, "ReShade's overlay", refused ? "stays closed while Luma's is open" : "opens beside Luma's");
      Report(kept_closed && overlay.Get().open, "Luma's while ReShade's is open", kept_closed ? "stays closed" : "opens beside it");
   }
   main.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
   main.Present(8);
   Report(CountOverlay(main.Capture(), true) > OVERLAY.width * OVERLAY.height / 2, "Luma's overlay on another swapchain", "is on top of the effect");
   overlay.set(false, 100.f);
   Set("Luma.Display.OutputMode", "SDR");
   main.TryPresent();
   main.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
   CheckEffect(main, false, "SDR");
   check_seen(false, "SDR");
   main.Destroy();
   {
      Presenter compute(surface, compute_family);
      compute.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
      CheckEffect(compute, false, "a queue without graphics");
      compute.Destroy();
   }
   const LayerCounts counts = GetCounts();
   Report(counts.dead_waits == 0 && counts.dead_semaphores == 0, "the waits", std::to_string(counts.dead_waits + counts.dead_semaphores) + " that nothing ends");

   const VkPipelineLayout layout = CreatePipelineLayout({});
   const VkPipeline pipeline = CreateComputePipeline(layout, LoadShader("EmptyCS"), "EmptyCS");
   main.more = [pipeline](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdDispatch(commands, 1, 1, 1);
      vkCmdDispatch(commands, 2, 1, 1); // The add-on's
   };
   main.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
   WatchStdin();
   main.Present(8);
   printf("ready\n");
   fflush(stdout);
   while (!quit)
      main.Present();
   main.Destroy();
}

// Another ReShade beside the one next to Luma, as the layer of one that's installed for all games: it refuses to load
void LoadOtherReShade()
{
   const std::filesystem::path folder = "OtherReShade";
   std::filesystem::create_directory(folder);
   std::filesystem::copy_file("ReShade64.dll", folder / "ReShade64.dll", std::filesystem::copy_options::overwrite_existing);
   const HMODULE other = LoadLibraryW(std::filesystem::absolute(folder / "ReShade64.dll").c_str());
   if (other)
      Fail("the other ReShade isn't refused", 0);
}

// Each of Luma's frames has its Reflex markers, and the present of it their ID, also with a present inside of another one
void CheckPresentIds(Presenter& main)
{
   constexpr uint32_t COUNT = 20;
   main.Present(80); // Luma looks for the app's own first
   const LayerCounts before = GetCounts();
   main.Present(COUNT);
   const LayerCounts after = GetCounts();
   const uint32_t identified = after.identified_presents - before.identified_presents, marked = after.marked_presents - before.marked_presents;
   Report(identified == COUNT && marked == COUNT, "the presents' IDs", std::to_string(identified) + " of " + std::to_string(COUNT) + " have one, " + std::to_string(marked) + " that of Reflex's marker");
}

// Games look for a GPU with an instance of its own first: the loader frees its layers with it
void MakeOtherInstance(const std::vector<const char*>& layers)
{
   const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(LoadLibraryW(L"vulkan-1.dll"), "vkGetInstanceProcAddr"));
   const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .enabledLayerCount = uint32_t(layers.size()), .ppEnabledLayerNames = layers.data()};
   VkInstance other = VK_NULL_HANDLE;
   Check(reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"))(&info, nullptr, &other), "vkCreateInstance of the first instance");
   reinterpret_cast<PFN_vkDestroyInstance>(get(other, "vkDestroyInstance"))(other, nullptr);
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll>", argc);
   const bool checks_ids = argc > 3 && strcmp(argv[3], "reshade") == 0 && strcmp(argv[1], "nvidia") == 0;
   if (checks_ids)
      SetEnvironmentVariableA("LUMA_TEST_LATENCY", "1"); // The module's option
   const HMODULE luma = LoadLibraryA(argv[2]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   const auto check_changes = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaDisplayChanges"));
   OverlayControl overlay;
   if (!check_changes || !overlay.Load(luma))
      Fail("the module isn't this test's", 0);
   const auto load_module = [&](auto& function, const char* name) {
      function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(luma, name));
      if (!function)
         Fail(name, 0);
   };
   load_module(module.fake_display, "LumaDisplayFake");
   load_module(module.is_hdr, "LumaDisplayIsHdr");
   load_module(module.set, "LumaSettingSet");
   load_module(module.edit, "LumaSwapchainEdit");
   load_module(module.get_output, "LumaOutputGet");
   load_module(module.record_passes, "LumaRecordPasses");
   load_module(module.count_upgraded, "LumaUpgradedImages");
   load_module(module.set_game_hdr, "LumaGameHdrSet");
   load_module(module.wants_hdr10_plus, "LumaWantsHdr10Plus");
   load_module(module.reload_shaders, "LumaReloadShaders");
   load_module(module.has_jobs, "LumaHasJobs");
   load_module(module.use_queue, "LumaQueueLibrary");
   load_module(module.trace, "LumaTrace");
   const std::string mode = argc > 3 ? argv[3] : "";
   const bool only_surface = mode == "surface", drivers_handles = mode == "handles";
   const bool reshade = mode.starts_with("reshade");
   if ((only_surface || drivers_handles || reshade) && !module.fake_display())
      Fail("the test's display: Luma could change the PC's", 0);
   const char* const changes_error = check_changes();
   Report(!changes_error, "a change of the display's configuration", changes_error ? changes_error : "each swapchain sees it, once");

   std::vector<const char*> layers = {"VK_LAYER_LUMA_present", VALIDATION_LAYER};
   if (drivers_handles)
      layers.pop_back();
   if (mode == "reshadelayer")
      layers.insert(layers.begin(), "VK_LAYER_LUMA_test_reshade");
   if (reshade)
   {
      RequireGpuLock();
      if (mode == "reshade")
         LoadOtherReShade();
      MakeOtherInstance(layers);
   }
   CreateInstance("Luma display test", VK_API_VERSION_1_2, drivers_handles ? nullptr : mode == "reshadereal" ? &OnReShadeMessage
                                                                                                             : &OnMessage,
      layers);
   if (mode == "reshade")
      LoadOtherReShade(); // Beside the one the instance loaded
   const HMODULE layer_module = GetModuleHandleW(L"PresentLayer.dll");
   const auto load = [&](auto& function, const char* name) {
      function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(layer_module, name));
      if (!function)
         Fail(name, 0);
   };
   load(layer.capture, "Capture");
   load(layer.get, "GetPresented");
   load(layer.refuse_pass, "RefusePass");
   load(layer.track, "Track");
   load(layer.refuse_submit, "RefuseSubmit");
   load(layer.refuse_submit_after_present, "RefuseSubmitAfterPresent");
   load(layer.get_counts, "GetCounts");
   load(layer.get_created, "GetCreated");
   load(layer.refuse_surfaces, "RefuseSurfaces");
   load(layer.slow_presents, "SlowPresents");
   load(layer.count_idles, "CountIdles");
   load(layer.hold, "Hold");
   load(layer.has_swapchain, "HasSwapchain");
   load(surface_layer.get_chain, "GetCreatedChain");
   load(surface_layer.set_formats, "SetFormats");
   load(surface_layer.set_reused, "SetReused");
   load(surface_layer.count_exclusive, "CountExclusive");
   load(surface_layer.lose_device, "LoseDevice");
   load(surface_layer.set_fault_address, "SetFaultAddress");
   load(surface_layer.set_queue_user, "SetQueueUser");
   layer.track();
   if (reshade)
      surface_layer.set_formats(SurfaceFormats::Hdr);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily(), compute_family = FindComputeFamily();
   if (compute_family == UINT32_MAX)
      Fail("no queue without graphics", 0);
   const HWND window = CreateAppWindow(L"Luma Vulkan display test", EXTENT.width, EXTENT.height);
   const HWND other_window = CreateAppWindow(L"Luma Vulkan display test, the other window", OTHER_EXTENT.width, OTHER_EXTENT.height, SW_HIDE);
   SetWindowPos(other_window, nullptr, 0, 500, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
   const VkSurfaceKHR surface = CreateSurface(window, family), other_surface = CreateSurface(other_window, family);
   VkBool32 presentable = VK_FALSE;
   Check(vkGetPhysicalDeviceSurfaceSupportKHR(physical_device, compute_family, surface, &presentable), "vkGetPhysicalDeviceSurfaceSupportKHR");
   if (!presentable)
      Fail("the queue without graphics can't present", compute_family);
   const VkDeviceQueueCreateInfo queue_infos[] = {GetQueueInfo(family), GetQueueInfo(compute_family)};
   std::vector<const char*> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_MUTABLE_FORMAT_EXTENSION_NAME};
   if (only_surface)
      extensions.push_back(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
   const VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, .timelineSemaphore = VK_TRUE};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = only_surface || drivers_handles ? &timeline : nullptr,
      .queueCreateInfoCount = 2,
      .pQueueCreateInfos = queue_infos,
      .enabledExtensionCount = uint32_t(extensions.size()),
      .ppEnabledExtensionNames = extensions.data()});
   const auto end_app = [&] {
      DestroyDevice();
      vkDestroySurfaceKHR(instance, surface, nullptr);
      vkDestroySurfaceKHR(instance, other_surface, nullptr);
      EndApp();
   };
   if (only_surface || drivers_handles)
   {
      Presenter presenter(surface, family);
      if (only_surface)
         CheckSurface(presenter, window);
      else
         CheckDriversHandles(presenter);
      presenter.Destroy();
      end_app();
   }
   if (mode == "publishing")
   {
      Presenter presenter(surface, family);
      presenter.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
      CheckCompositionShader(presenter);
      presenter.Destroy();
      end_app();
   }
   if (reshade)
   {
      Presenter presenter(surface, family);
      if (checks_ids)
      {
         presenter.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
         CheckPresentIds(presenter);
         presenter.Destroy();
         Set("Luma.FrameGeneration.LowLatency", "Off");
      }
      CheckReShade(presenter, surface, compute_family, overlay);
      const auto runs_below = reinterpret_cast<bool (*)(const void*)>(GetProcAddress(luma, "LumaReShadeRunsBelow"));
      if (!runs_below)
         Fail("LumaReShadeRunsBelow", 0);
      const void* const table = *reinterpret_cast<const void**>(device);
      const bool is_below = runs_below(table);
      DestroyDevice();
      const bool stays_below = runs_below(table);
      if (mode != "reshadelayer")
         Report(is_below && !stays_below, "the device", stays_below ? "is still known after its end" : is_below ? "is forgotten with its end"
                                                                                                                : "isn't known");
      vkDestroySurfaceKHR(instance, surface, nullptr);
      vkDestroySurfaceKHR(instance, other_surface, nullptr);
      EndApp();
   }
   // Luma turned its extension on
   const auto set_metadata = [&](VkSwapchainKHR swapchain) {
      const VkHdrMetadataEXT metadata = {.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT, .maxLuminance = 4000.f};
      reinterpret_cast<PFN_vkSetHdrMetadataEXT>(GetDeviceFunction("vkSetHdrMetadataEXT"))(device, 1, &swapchain, &metadata);
   };

   Presenter main(surface, family);
   VkSwapchainCreateInfoKHR info = GetSwapchainInfo(surface, EXTENT.width, EXTENT.height);
   info.flags = VK_SWAPCHAIN_CREATE_DEFERRED_MEMORY_ALLOCATION_BIT_EXT; // As from an app with VK_EXT_swapchain_maintenance1
   main.Create(info);
   VkSwapchainCreateInfoKHR created = {};
   layer.get_created(&created);
   Report(created.flags == 0, "a swapchain with deferred memory", created.flags ? "is asked of the driver" : "has it from the start");
   const bool hdr = created.imageColorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT;
   printf("  presents %s\n", hdr ? "HDR10" : "SDR, the surface has no HDR10");

   const LayerCounts own = GetCounts();
   Report(own.metadata == (hdr ? 1u : 0u), "Luma's HDR metadata", std::to_string(own.metadata) + " times, " + std::to_string(own.max_luminance) + " nits");
   set_metadata(main.handle);
   Report(GetCounts().metadata == own.metadata, "the app's for the swapchain Luma presents to", GetCounts().metadata == own.metadata ? "is left out" : "replaces Luma's");

   const Color color = main.GetColor(), composed = GetComposed(hdr);
   Report(IsApps(CaptureWithoutToast(main, color), color), "the app's first images", "all of them the app's");
   Report(IsNear(color, composed, hdr ? 2 : 1), "the app's image", ToString(color) + ", as calculated " + ToString(composed));
   {
      Presenter other(other_surface, family);
      layer.refuse_pass(); // Composition's: the app gets its own
      other.Create(GetSwapchainInfo(other_surface, OTHER_EXTENT.width, OTHER_EXTENT.height));
      set_metadata(other.handle);
      const LayerCounts passed = GetCounts();
      Report(passed.metadata == own.metadata + 1 && passed.max_luminance == 4000.f, "the app's for its own swapchain", passed.metadata == own.metadata + 1 ? "is passed on" : "is lost");
      const Color beside = main.GetColor();
      Report(beside == color, "the image beside a swapchain Luma doesn't present to", ToString(beside) + ", before " + ToString(color));
      const Color other_color = other.GetColor();
      Report(std::abs(other_color[2] - 191) <= 1, "that swapchain's image", ToString(other_color));
      CheckTrace(other, "a captured frame without composition", 0);
      other.Create(GetSwapchainInfo(other_surface, OTHER_EXTENT.width, OTHER_EXTENT.height)); // Luma's now
      other.GetColor();
      const Color again = main.GetColor();
      Report(again == color, "the image beside another swapchain of Luma's", ToString(again) + ", before " + ToString(color));
      other.Destroy();
   }

   CheckTrace(main, "a captured frame", 1);
   CheckTracedResize(main, window);
   CheckCompositionShader(main);
   Report(IsApps(CaptureWithoutToast(main, color), color), "the app's images without the reload's toast", "all of them the app's"); // It'd be the overlay in all that follows

   // A drag of the slider
   constexpr float DARK = 100.f;
   constexpr int STEPS = 12;
   overlay.set(true, DARK);
   main.Present(8); // Its layout is done
   const int dark = GetBrightest(main.Capture()), first_frames = overlay.set(true, DARK);
   for (int step = 1; step <= STEPS; step++)
   {
      overlay.set(true, DARK + 25.f * float(step));
      main.Present();
   }
   const int bright = GetBrightest(main.Capture()), frames = overlay.set(true, DARK);
   Report(frames == first_frames + STEPS + 1, "the overlay while its brightness changes", std::to_string(frames - first_frames) + " more frames of the same window in " + std::to_string(STEPS + 1));
   Report(hdr ? bright > dark + 20 : bright == dark, "its brightness", std::to_string(dark) + ", then " + std::to_string(bright));
   const LayerCounts before = GetCounts();
   main.Present();
   const uint32_t overlay_submit = GetCounts().submits - before.submits; // The last one
   CheckRefusedSubmit(main, overlay_submit, "the overlay's submit");
   CheckDetaching(main, overlay, color);
   CheckQueueTurns(main, overlay);
   overlay.set(false, DARK);
   main.Present(2);
   CheckRefusedSubmit(main, 2, "composition's submit"); // After the app's own
   CheckRefusedFirst(main, 2, 3, "composition's submit");

   // Without the sRGB format's support for them, the storage images are for the other view
   constexpr VkFormat VIEWS[] = {VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM};
   const VkImageFormatListCreateInfo views = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = 2, .pViewFormats = VIEWS};
   info = GetSwapchainInfo(surface, EXTENT.width, EXTENT.height, VK_FORMAT_B8G8R8A8_SRGB);
   info.pNext = &views;
   info.flags = VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
   info.imageUsage |= VK_IMAGE_USAGE_STORAGE_BIT;
   main.Create(info);
   layer.get_created(&created);
   const Color srgb = main.GetColor();
   Report(!(created.imageUsage & VK_IMAGE_USAGE_STORAGE_BIT) && std::abs(srgb[2] - color[2]) <= 3, "an sRGB swapchain with storage", ToString(srgb) + ", without sRGB " + ToString(color));
   main.Destroy();

   // On a queue without graphics, to images only one queue has at a time: the app's to the graphics queue, and with the swapchain's back
   Presenter compute(surface, compute_family);
   compute.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
   const Color moved = compute.GetColor();
   Report(moved == color, "the image on a queue without graphics", ToString(moved) + ", on the other " + ToString(color));
   constexpr uint32_t PRESENTS = 4, SUBMITS = 6; // The app's, two there, composition's, two back
   const LayerCounts start = GetCounts();
   compute.Present(PRESENTS);
   const LayerCounts end = GetCounts();
   Report(end.submits - start.submits == PRESENTS * SUBMITS, "its submits", std::to_string(end.submits - start.submits) + " in " + std::to_string(PRESENTS) + " presents");
   Report(end.moves - start.moves == PRESENTS * 3, "its images", std::to_string(end.moves - start.moves) + " were released by a queue and acquired by the other");
   constexpr std::pair<uint32_t, const char*> REFUSED[] = {{2, "the release to the graphics queue"}, {3, "the acquire on it"}, {5, "the release from it"}, {6, "the acquire back"}};
   for (const auto& [submit, name] : REFUSED)
      CheckRefusedSubmit(compute, submit, name);
   for (const auto& [submit, name] : std::span(REFUSED).first(2))
      CheckRefusedFirst(compute, submit, submit + 1, name);
   CheckRefusedFirst(compute, 4, 7, "composition's submit on the graphics queue");
   // The overlay's window on the graphics queue then. It's open when the app ends its swapchain and device.
   overlay.set(true, DARK);
   overlay.detach(true);
   CheckDetached(compute, overlay, color, "the detached overlay of the queue without graphics");
   CheckLongWork(compute, overlay, color);
   overlay.detach(true);
   CheckDetached(compute, overlay, color, "the detached overlay after long work");
   compute.Destroy();
   Report(!overlay.GetWindow(), "the overlay's window without the app's swapchain", overlay.GetWindow() ? "is still there" : "is gone");

   // At the end: Luma tells it once. Without the setting for reports.
   compute.Create(GetSwapchainInfo(surface, EXTENT.width, EXTENT.height));
   surface_layer.lose_device(true);
   Report(compute.TryPresent() == VK_ERROR_DEVICE_LOST && compute.TryPresent() == VK_ERROR_DEVICE_LOST, "a present to a lost device", "is the app's to handle");
   // One that still stays when the device goes: validation reports what is left
   const VkFence fences[] = {compute.frames[0].done, compute.frames[1].done};
   layer.hold(true, fences, 2);
   compute.Destroy();
   layer.hold(false, nullptr, 0);
   end_app();
}
