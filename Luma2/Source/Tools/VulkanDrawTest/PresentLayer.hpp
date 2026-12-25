#pragma once

#include <cstdint>

#include <vulkan/vulkan.h>

// What PresentLayer.dll kept of a present
struct PresentedImage
{
   VkExtent2D extent = {};
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   const uint32_t* pixels = nullptr; // The layer's, to the next capture
};

// The next `count` presents of images with the width are kept, instead of those of before
using PresentLayerCapture = void (*)(uint32_t count, uint32_t width);
// The n-th present kept. False when there is none.
using PresentLayerGet = bool (*)(uint32_t index, PresentedImage* image);
// The vkDeviceWaitIdle so far, of the app, Luma and the SDKs
using PresentLayerCountIdles = uint32_t (*)();
// The next render pass isn't made
using PresentLayerRefusePass = void (*)();
// The next command pool isn't made
using PresentLayerRefusePool = void (*)();
// From then on there is no memory of the types with all these properties for allocations of the size and larger ones. No flags: there is again.
using PresentLayerRefuseMemory = void (*)(VkMemoryPropertyFlags flags, VkDeviceSize size);
// Since the last RefuseMemory
using PresentLayerCountRefusals = uint32_t (*)();
// The usage of the last buffer of the size, and of the last vkGetDeviceBufferMemoryRequirements for one: 0 without
using PresentLayerGetBufferUsage = void (*)(VkDeviceSize size, VkBufferUsageFlags* created, VkBufferUsageFlags* asked);
// The next framebuffer isn't made. The app ends at a render pass that begins without one.
using PresentLayerRefuseFramebuffer = void (*)();

// Of the app and Luma
struct LayerCounts
{
   uint32_t metadata = 0; // Swapchains that were given HDR metadata
   float max_luminance = 0.f; // The last one's
   uint32_t presents = 0;
   uint32_t last_width = 0; // Of the last one's images
   uint32_t identified_presents = 0; // With an ID (VK_KHR_present_id)
   uint32_t marked_presents = 0; // With that of the last present start marker of Reflex, above the present's before
   uint64_t present_id = 0; // The last one's, 0 without
   uint32_t markers = 0; // Of Reflex
   // From Track on
   uint32_t submits = 0;
   uint32_t refused_submits = 0; // By RefuseSubmit. vkQueueSubmit2's aren't, nor counted: Luma doesn't call it.
   uint32_t moves = 0; // Images released by a queue family and then acquired by the other
   uint32_t dead_waits = 0; // For a fence that nothing signals: they end at once, as if the time was over
   uint32_t dead_semaphores = 0; // Presents that wait for a semaphore that nothing signals: they go on without it
};

// Before the device: follows its submits, fences and semaphores
using PresentLayerTrack = void (*)();
// The n-th submit from now on is refused, as by a driver without memory. 0: none.
using PresentLayerRefuseSubmit = void (*)(uint32_t call);
// The first submit after the next present is, unless RefuseSubmit(0) comes before it
using PresentLayerRefuseSubmitAfterPresent = void (*)();
// From then on no queue can present to a surface, or they can again
using PresentLayerRefuseSurfaces = void (*)(bool refuse);
// SlowPresents: every present takes that long, 0 for as long as it does
using PresentLayerSlowPresents = void (*)(uint32_t milliseconds);
using PresentLayerGetCounts = void (*)(LayerCounts* counts);
// How the last swapchain was asked of the driver, without its chain
using PresentLayerGetCreated = void (*)(VkSwapchainCreateInfoKHR* info);

// Of its chain
struct CreatedChain
{
   VkFullScreenExclusiveEXT exclusive = VK_FULL_SCREEN_EXCLUSIVE_DEFAULT_EXT;
   VkPresentScalingFlagsEXT scaling = 0;
};

using PresentLayerGetCreatedChain = void (*)(CreatedChain* chain);

enum class SurfaceFormats : uint8_t
{
   Real,
   Hdr, // The real SDR ones, HDR10 and scRGB. A swapchain in HDR is made in SDR's color space, whatever the display does.
   Sdr,
};

using PresentLayerSetFormats = void (*)(SurfaceFormats formats);
// How often exclusive fullscreen was asked for. It never gets to the driver.
using PresentLayerCountExclusive = uint32_t (*)();
// From then on every fence wait, or every present, tells that the device is lost, and vkGetDeviceFaultInfoEXT has a report
using PresentLayerLoseDevice = void (*)(bool at_present);
// From then on the families without graphics have no compute either, as those of a GPU that presents from its transfer queues
using PresentLayerHideCompute = void (*)();
// From then on the compute pipelines made with the module are one with one handle, which goes with the last one's destruction
using PresentLayerSharePipelines = void (*)(VkShaderModule module);
