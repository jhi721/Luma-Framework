#pragma once

#include <chrono>
#include <cstdint>

#include <Windows.h>

#include <vulkan/vulkan.h>

// What PresentLayer.dll kept of a present
struct PresentedImage
{
   VkExtent2D extent = {};
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   const uint32_t* pixels = nullptr; // The layer's, to the next capture
   int64_t returned = 0; // When its present came back from the driver, by GetMicroseconds. 0: it hasn't.
};

// The same clock for the app and the layer
inline int64_t GetMicroseconds()
{
   return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// LUMA_TEST_PROBE: only this texel is kept, without a wait in the present, whose `returned` is then not before the GPU is done with the image. Else a
// present waits for the copy of the whole image, which slows the frames and so changes their latency.
constexpr uint32_t PROBE_TEXEL = 10; // Of both axes

inline bool IsProbing()
{
   char text[4] = "";
   return GetEnvironmentVariableA("LUMA_TEST_PROBE", text, sizeof(text)) != 0;
}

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
   uint32_t held_waits = 0; // During Hold
   uint32_t endless_waits = 0; // Those of them without a timeout, which end at once
   uint32_t held_destroys = 0; // What was destroyed during Hold, by Luma or the app
   uint32_t overlaps = 0; // Submits while another thread had the queue, by SetQueueUser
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
// From then on no fence but these of the app ends in time for whoever waits, as if the GPU still worked for them: it really is done, so that what is
// destroyed too early can't hurt it. Until `hold` is false.
using PresentLayerHold = void (*)(bool hold, const VkFence* app_fences, uint32_t count);
// Whether the driver still has it
using PresentLayerHasSwapchain = bool (*)(VkSwapchainKHR swapchain);
using PresentLayerGetCounts = void (*)(LayerCounts* counts);

// Of presents or acquires
struct ResultCounts
{
   void Add(VkResult result)
   {
      succeeded += result == VK_SUCCESS;
      suboptimal += result == VK_SUBOPTIMAL_KHR;
      out_of_date += result == VK_ERROR_OUT_OF_DATE_KHR;
   }

   uint32_t succeeded = 0;
   uint32_t suboptimal = 0;
   uint32_t out_of_date = 0;
};

struct DriverResults
{
   ResultCounts presents, acquires;
};

// What the driver returned since the last call, for all the swapchains
using PresentLayerTakeResults = void (*)(DriverResults* results);
// From then on the presents that succeed are suboptimal, as those a driver scales to a window with another size, or they are no longer
using PresentLayerMakeSuboptimal = void (*)(bool suboptimal);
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

// What the next question for the surface's size is told, as if its window had it then
using PresentLayerSetSurfaceExtent = void (*)(VkExtent2D extent);
using PresentLayerSetFormats = void (*)(SurfaceFormats formats);
// The handles that the images of a replaced swapchain have from then on: NVIDIA's driver gives them to new images while it still exists
using PresentLayerSetReused = void (*)(VkSwapchainKHR swapchain, const VkImage* images, uint32_t count);
// How often exclusive fullscreen was asked for. It never gets to the driver.
using PresentLayerCountExclusive = uint32_t (*)();

// Of the draws and dispatches that FollowLayouts follows, and the sets that were bound for their pipelines
struct LayoutCounts
{
   uint32_t calls = 0;
   uint32_t sets = 0;
   uint32_t others = 0; // Those of them that were bound through another layout than the pipeline's
   uint32_t first_binds = 0; // How often set 0 was bound or pushed
};

// Follows vkCmdDraw, vkCmdDrawIndexed and vkCmdDispatch until `follow` is false, of command buffers that begin in between. `counts`, which can be null, gets those
// since the last call.
using PresentLayerFollowLayouts = void (*)(bool follow, LayoutCounts* counts);
// From then on every fence wait, or every present, tells that the device is lost, and vkGetDeviceFaultInfoEXT has a report
using PresentLayerLoseDevice = void (*)(bool at_present);
// From then on every vkQueueSubmit tells that the device is lost. Only without Track.
using PresentLayerLoseDeviceAtSubmit = void (*)();
// Where that report has the fault
using PresentLayerSetFaultAddress = void (*)(VkDeviceAddress address);
// The calling thread has the queue, or no longer: Luma's lock is to keep the submits of the others out meanwhile
using PresentLayerSetQueueUser = void (*)(bool uses);
// While it holds, the fences of the submits that signal D3D's aren't signaled for a wait with an end
using PresentLayerHoldShared = void (*)(bool hold);
// From then on the frames that Luma's watcher of frame generation waits for never get drawn: the waits tell that the device is lost
using PresentLayerLoseFrames = void (*)();
// From then on the families without graphics have no compute either, as those of a GPU that presents from its transfer queues
using PresentLayerHideCompute = void (*)();
// From then on the compute pipelines made with the module are one with one handle, which goes with the last one's destruction
using PresentLayerSharePipelines = void (*)(VkShaderModule module);
// Whether the driver has it for the last device's GPU, whatever Luma hides
using PresentLayerHasExtension = bool (*)(const char* name);
// `work` is called once, in the next vkCreateSwapchainKHR, as if the driver did it
using PresentLayerSetDriversWork = void (*)(void (*work)());
// The errors of the validation layer, when the app's own instance has it and VK_EXT_debug_utils, go to `callback` too. None: no longer, before the
// instance goes. False when there is no messenger to be had.
using PresentLayerSetMessenger = bool (*)(PFN_vkDebugUtilsMessengerCallbackEXT callback);
