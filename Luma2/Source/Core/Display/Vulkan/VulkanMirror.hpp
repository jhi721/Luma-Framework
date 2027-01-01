#pragma once

#include <cstdint>
#include <optional>
#include <deque>
#include <memory>
#include <span>
#include <vector>

#include "Display/Display.hpp"
#include "Display/Vulkan/VulkanSwapchain.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "System/MonitorDisplay.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

// Mirror (Display::Swapchain::Mode) on Vulkan: the swapchain has the output mode's format and color space, the game
// gets images of Luma's in its own, and composition writes them to the real ones at each present. The handle, the
// image indices and the acquires stay the swapchain's. Only the game can replace it (AskForReplacement).
namespace Luma {
namespace Display {
namespace Swapchain {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

struct Request
{
   Request() = default;
   Request(const Request&) = delete;
   Request& operator=(const Request&) = delete;

   VkSwapchainCreateInfoKHR info = {}; // The game's when it isn't managed
   bool managed = false;
   bool exclusive_replaced = false; // It's left without the game's exclusive fullscreen
   OutputMode output = OutputMode::Sdr;
   System::Display::Info display;

   // Copies of the game's structures ahead of one that's left out of `info`
   union Structure
   {
      VkBaseInStructure base;
      VkSurfaceFullScreenExclusiveInfoEXT fullscreen;
      VkSurfaceFullScreenExclusiveWin32InfoEXT fullscreen_window;
      VkSwapchainPresentModesCreateInfoEXT present_modes;
      VkSwapchainPresentScalingCreateInfoEXT present_scaling;
      VkDeviceGroupSwapchainCreateInfoKHR device_group;
      VkSwapchainLatencyCreateInfoNV latency;
      VkSwapchainPresentBarrierCreateInfoNV present_barrier;
   };

   std::deque<Structure> chain; // Their addresses stay
   VkSwapchainLatencyCreateInfoNV latency = {}; // Luma's own, ahead of the rest
   VkSwapchainPresentScalingCreateInfoEXT scaling = {}; // Too
};

// What luma_status shows, of the swapchain presented last
struct Status
{
   SwapchainInfo swapchain; // The real one
   VkExtent2D game_size = {};
   bool mirror = false; // The game's images are Luma's, otherwise it presents by itself
   bool composed = false; // The last present ran composition
   OutputMode output = OutputMode::Sdr;
   VkFormat game_format = VK_FORMAT_UNDEFINED;
   VkColorSpaceKHR game_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   System::Display::Info display;
};

// Fills `request`, not managed in Native mode or when Luma can't present in the game's place (logged).
// Made for Reflex where Luma can run it. No exclusive fullscreen if `windowed`, borderless or frame generation's.
void MakeRequest(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game, HWND window, bool windowed, Request& request);

inline bool AsksExclusive(const VkSwapchainCreateInfoKHR& info)
{
   const auto* const exclusive = Utils::Vulkan::FindInChain<VkSurfaceFullScreenExclusiveInfoEXT>(info.pNext, VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT);
   return exclusive && (exclusive->fullScreenExclusive == VK_FULL_SCREEN_EXCLUSIVE_ALLOWED_EXT || exclusive->fullScreenExclusive == VK_FULL_SCREEN_EXCLUSIVE_APPLICATION_CONTROLLED_EXT);
}

bool HasLatencyMode(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& info);
// After the real swapchain was created. False when the game's images couldn't be.
bool AddMirror(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, const VkSwapchainCreateInfoKHR& game, const Request& request, HWND window,
   std::span<const VkImage> real_images);
bool WaitForMirror(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout_ns);
void RemoveMirror(VkDevice device, VkSwapchainKHR swapchain);
// The real swapchain goes before the game destroys its handle: only the game's images stay, for as long as they're held
std::shared_ptr<const void> RetireMirror(VkDevice device, VkSwapchainKHR swapchain);
// While the device lives
void RemoveMirrors(VkDevice device);
bool HasMirrors();
// Any thread
bool HasMirror(VkDevice device, VkSwapchainKHR swapchain);
// What the game draws to, empty when it's the swapchain's own images
std::vector<VkImage> GetGameImages(VkDevice device, VkSwapchainKHR swapchain);
// How they were created: the game's request with Luma's usages, and the upgraded format (Options::upgrade_buffer)
VkSwapchainCreateInfoKHR GetGameImagesInfo(const DeviceDispatch& dispatch, const VkSwapchainCreateInfoKHR& game);

// Presenting thread. The shaders' display settings follow the swapchain; false when it isn't a mirror's.
bool ApplyOutputMode(VkDevice device, VkSwapchainKHR swapchain);
// Presenting thread: what the present waits for in place of `wait_semaphores`, null when they stay
VkSemaphore Compose(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, VkQueue queue, uint32_t image_index, std::span<const VkSemaphore> wait_semaphores);
// In place of Compose without a queue to draw on: makes the image presentable
VkSemaphore PrepareUncomposed(const DeviceDispatch& dispatch, VkSwapchainKHR swapchain, VkQueue queue, uint32_t image_index, std::span<const VkSemaphore> wait_semaphores);
// Presenting thread, last. Turns a success into VK_ERROR_OUT_OF_DATE_KHR, once, when another output mode is wanted.
VkResult AskForReplacement(VkDevice device, const VkPresentInfoKHR& present, VkResult result);
// Presenting thread, after Compose
void RecordStatus(const SwapchainInfo& swapchain, bool composed);
// Any thread. None before the first present and once that swapchain is gone.
std::optional<Status> GetStatus();
} // namespace Vulkan
} // namespace Swapchain
} // namespace Display
} // namespace Luma
