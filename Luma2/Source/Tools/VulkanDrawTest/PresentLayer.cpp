// A Vulkan layer between everything else, the frame generation SDKs too, and the driver: it reads back the images that are presented, generated
// ones as well. It can also refuse a render pass, a framebuffer, a command pool, memory or a submit, hide the compute of queue families, give
// pipelines created alike one handle, and follow what fences and semaphores wait for: what would never end isn't passed on. It has surfaces with HDR
// and without it, exclusive fullscreen and lost devices of its own, for which nothing changes on the PC. With LUMA_LAYER_AMD_DRIVER the GPU's driver has the
// ID of AMD's, by which DXVK makes other shaders, and with LUMA_LAYER_NO_MULTI_DRAW it has no VK_EXT_multi_draw, as AMD's. Its counts, and what it refuses, are of all the app's devices.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <semaphore>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <Windows.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include "../VulkanCaptureTest/VulkanLayer.hpp"
#include "PresentLayer.hpp"

namespace {
struct Swapchain
{
   VkDevice device = VK_NULL_HANDLE;
   VkExtent2D extent = {};
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   std::vector<VkImage> images;
   std::vector<VkSemaphore> copied; // One per image, free again once the image is acquired
   std::vector<VkImage> reused; // SetReused's
};

struct Kept
{
   VkExtent2D extent = {};
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   std::vector<uint32_t> pixels;
   int64_t returned = 0;
   int64_t done = 0; // The GPU, when probing
};

std::atomic<uint32_t> idles = 0;
std::atomic<uint32_t> probes = 0; // Not done yet
std::atomic<uint32_t> present_milliseconds = 0;
std::atomic<bool> refuses_pass = false;
std::atomic<bool> refuses_pool = false;
std::atomic<bool> refuses_framebuffer = false;
std::atomic<bool> hides_compute = false;
std::atomic<bool> refuses_surfaces = false;
std::atomic<SurfaceFormats> surface_formats = SurfaceFormats::Real;
std::atomic<uint64_t> surface_extent = 0; // SetSurfaceExtent's: the width, then the height
std::atomic<uint32_t> exclusives = 0;
std::atomic<void (*)()> drivers_work = nullptr;
std::atomic<bool> makes_suboptimal = false;
std::atomic<bool> loses_at_present = false, loses_at_wait = false, loses_at_submit = false, loses_frames = false;
std::atomic<DWORD> queue_user = 0; // SetQueueUser's thread
std::atomic<VkDeviceAddress> fault_address = 0x12345000;

// What the submits do, from Track on
using Move = std::tuple<VkImage, uint32_t, uint32_t>; // From a queue family to another
std::atomic<bool> tracks = false;
std::mutex tracking_mutex; // Of these

bool holds = false;
std::set<VkFence> app_fences; // Hold's

struct Tracked
{
   std::map<VkCommandBuffer, std::vector<Move>> recorded_moves;
   std::multiset<Move> released;
   std::set<VkFence> idle_fences; // Not signaled, and nothing that was submitted signals them
   std::set<VkSemaphore> signaled; // By what was submitted, and not waited for
};

std::map<VkDevice, Tracked> tracked; // Two devices can have the same handles
std::atomic<bool> holds_shared = false;
std::set<VkSemaphore> imported; // D3D's fences, never forgotten
std::set<VkFence> shared_fences; // Of the submits that signal one of them
uint32_t submits_left = 0; // The one that reaches 0 is refused
bool refuses_after_present = false;
LayerCounts counts;
DriverResults driver_results;
uint64_t marked_present = 0; // The ID of the last present start marker

std::mutex mutex; // Of the rest
VkSwapchainCreateInfoKHR last_created = {};
CreatedChain last_chain;

// FollowLayouts'
struct BoundLayouts
{
   VkPipeline pipeline = VK_NULL_HANDLE;
   std::map<uint32_t, VkPipelineLayout> sets;
};

std::atomic<bool> follows_layouts = false;
std::mutex layouts_mutex; // Of these
LayoutCounts layout_counts;
std::map<VkPipelineLayout, uint32_t> set_counts;
std::map<VkPipeline, VkPipelineLayout> pipeline_layouts; // Of graphics and compute pipelines
std::map<std::pair<VkCommandBuffer, VkPipelineBindPoint>, BoundLayouts> bound_layouts;

struct Queue
{
   VkDevice device = VK_NULL_HANDLE;
   uint32_t family = 0;
};

std::map<VkQueue, Queue> queues;
std::map<VkSwapchainKHR, Swapchain> swapchains;
uint32_t wanted = 0, wanted_width = 0;
std::vector<Kept> kept;
VkMemoryPropertyFlags refused_flags = 0; // None: no memory is refused
VkDeviceSize refused_size = 0;
uint32_t refusals = 0;
VkShaderModule shared_module = VK_NULL_HANDLE; // Of the device that made it, as the pipeline: the app names it to SharePipelines
VkDevice shared_device = VK_NULL_HANDLE;
VkPipeline shared_pipeline = VK_NULL_HANDLE;
uint32_t shared_count = 0;
std::map<VkDeviceSize, VkBufferUsageFlags> created_usages, asked_usages; // Of buffers, by size

// Not while the GPU works for this process: a driver may not take that well. What never ends isn't waited for.
void End(const Device& device, const char* error)
{
   printf("FAILED: PresentLayer, %s\n", error);
   fflush(stdout);
   static std::binary_semaphore idle(0);
   std::thread([device] {
      NEXT(device.handle, vkDeviceWaitIdle)(device.handle);
      idle.release();
   }).detach();
   if (!idle.try_acquire_for(std::chrono::seconds(5)))
   {
      printf("  the GPU was still at work after 5 seconds\n");
      fflush(stdout);
   }
   TerminateProcess(GetCurrentProcess(), 1);
}

void CountHeldDestroy()
{
   std::scoped_lock lock(tracking_mutex);
   counts.held_destroys += holds;
}

#define HELD_DESTROY(vulkan, function, Handle)                                                      \
   void VKAPI_CALL function(VkDevice device, Handle object, const VkAllocationCallbacks* allocator) \
   {                                                                                                \
      if (object != VK_NULL_HANDLE)                                                                 \
         CountHeldDestroy();                                                                        \
      NEXT(device, vulkan)(device, object, allocator);                                              \
   }
HELD_DESTROY(vkDestroyCommandPool, DestroyCommandPool, VkCommandPool)
HELD_DESTROY(vkDestroySemaphore, DestroySemaphore, VkSemaphore)
HELD_DESTROY(vkDestroyFramebuffer, DestroyFramebuffer, VkFramebuffer)
HELD_DESTROY(vkDestroyRenderPass, DestroyRenderPass, VkRenderPass)
HELD_DESTROY(vkDestroyImageView, DestroyImageView, VkImageView)
HELD_DESTROY(vkDestroyDescriptorPool, DestroyDescriptorPool, VkDescriptorPool)
HELD_DESTROY(vkDestroyBuffer, DestroyBuffer, VkBuffer)
HELD_DESTROY(vkFreeMemory, FreeMemory, VkDeviceMemory)
#undef HELD_DESTROY

void DestroySemaphores(const Swapchain& swapchain)
{
   for (const VkSemaphore semaphore : swapchain.copied)
      NEXT(swapchain.device, vkDestroySemaphore)(swapchain.device, semaphore, nullptr);
}

void VKAPI_CALL GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue)
{
   NEXT(device, vkGetDeviceQueue)(device, family, index, queue);
   std::scoped_lock lock(mutex);
   queues[*queue] = {device, family};
}

void VKAPI_CALL GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* queue)
{
   NEXT(device, vkGetDeviceQueue2)(device, info, queue);
   std::scoped_lock lock(mutex);
   queues[*queue] = {device, info->queueFamilyIndex};
}

template <typename T>
const T* FindStructure(const void* chain, VkStructureType type)
{
   auto* structure = static_cast<const VkBaseInStructure*>(chain);
   while (structure && structure->sType != type)
      structure = structure->pNext;
   return reinterpret_cast<const T*>(structure);
}

bool IsHdr(VkColorSpaceKHR color_space)
{
   return color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT || color_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
}

VkResult VKAPI_CALL CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* allocator, VkSwapchainKHR* created)
{
   VkSwapchainCreateInfoKHR used = *info;
   used.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   used.flags &= ~VkSwapchainCreateFlagsKHR(VK_SWAPCHAIN_CREATE_DEFERRED_MEMORY_ALLOCATION_BIT_EXT); // Only reported: Luma's views of its images would be invalid
   if (surface_formats == SurfaceFormats::Hdr && IsHdr(used.imageColorSpace))
      used.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   if (used.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR && surface_formats != SurfaceFormats::Real)
      used.presentMode = VK_PRESENT_MODE_FIFO_KHR; // NVIDIA's driver ends the process with it
   const auto* const exclusive = FindStructure<VkSurfaceFullScreenExclusiveInfoEXT>(info->pNext, VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT);
   const auto* const scaling = FindStructure<VkSwapchainPresentScalingCreateInfoEXT>(info->pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_EXT);
   // Only reported. The others stay, as Streamline's latency structure.
   auto* before_exclusive = reinterpret_cast<VkBaseInStructure*>(&used);
   while (exclusive && before_exclusive->pNext != reinterpret_cast<const VkBaseInStructure*>(exclusive))
      before_exclusive = const_cast<VkBaseInStructure*>(before_exclusive->pNext);
   if (exclusive)
      before_exclusive->pNext = static_cast<const VkBaseInStructure*>(exclusive->pNext);
   VkResult result = VK_SUCCESS;
   {
      const DriversCall call;
      if (void (*const work)() = drivers_work.exchange(nullptr))
         work();
      result = NEXT(device, vkCreateSwapchainKHR)(device, &used, allocator, created);
   }
   if (exclusive)
      before_exclusive->pNext = reinterpret_cast<const VkBaseInStructure*>(exclusive); // The chain is the caller's
   if (result != VK_SUCCESS)
      return result;
   last_created = *info;
   last_chain = {.exclusive = exclusive ? exclusive->fullScreenExclusive : VK_FULL_SCREEN_EXCLUSIVE_DEFAULT_EXT, .scaling = scaling ? scaling->scalingBehavior : 0};
   Swapchain swapchain = {.device = device, .extent = info->imageExtent, .format = info->imageFormat, .color_space = info->imageColorSpace};
   uint32_t count = 0;
   const auto get_images = NEXT(device, vkGetSwapchainImagesKHR);
   get_images(device, *created, &count, nullptr);
   swapchain.images.resize(count);
   get_images(device, *created, &count, swapchain.images.data());
   swapchain.copied.resize(count);
   for (VkSemaphore& semaphore : swapchain.copied)
   {
      const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      NEXT(device, vkCreateSemaphore)(device, &semaphore_info, nullptr, &semaphore);
   }
   std::scoped_lock lock(mutex);
   swapchains[*created] = std::move(swapchain);
   return result;
}

VkResult VKAPI_CALL GetSwapchainImages(VkDevice device, VkSwapchainKHR swapchain, uint32_t* count, VkImage* images)
{
   {
      std::scoped_lock lock(mutex);
      if (const auto found = swapchains.find(swapchain); found != swapchains.end() && !found->second.reused.empty())
      {
         const std::vector<VkImage>& reused = found->second.reused;
         *count = images ? std::min(*count, uint32_t(reused.size())) : uint32_t(reused.size());
         if (images)
            std::copy_n(reused.begin(), *count, images);
         return *count < reused.size() ? VK_INCOMPLETE : VK_SUCCESS;
      }
   }
   return NEXT(device, vkGetSwapchainImagesKHR)(device, swapchain, count, images);
}

void VKAPI_CALL DestroySwapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator)
{
   if (swapchain != VK_NULL_HANDLE)
      CountHeldDestroy();
   {
      const DriversCall call;
      NEXT(device, vkDestroySwapchainKHR)(device, swapchain, allocator);
   }
   std::scoped_lock lock(mutex);
   if (const auto found = swapchains.find(swapchain); found != swapchains.end())
   {
      DestroySemaphores(found->second);
      swapchains.erase(found);
   }
}

VkImageMemoryBarrier MakeBarrier(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags from_access, VkAccessFlags to_access)
{
   return {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = from_access,
      .dstAccessMask = to_access,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
}

// On the presenting queue, before the present, which then waits for `swapchain.copied`. What went wrong, or null.
const char* Keep(VkQueue queue, uint32_t family, const Swapchain& swapchain, const VkPresentInfoKHR& present)
{
   const Device found = FindDevice(queue);
   const VkDevice device = found.handle;
   const uint32_t index = present.pImageIndices[0];
   const bool probing = IsProbing();
   const VkDeviceSize size = probing ? sizeof(uint32_t) : VkDeviceSize(swapchain.extent.width) * swapchain.extent.height * sizeof(uint32_t);
   const VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   VkBuffer buffer = VK_NULL_HANDLE;
   if (NEXT(device, vkCreateBuffer)(device, &buffer_info, nullptr, &buffer) != VK_SUCCESS)
      return "vkCreateBuffer";
   VkMemoryRequirements requirements = {};
   NEXT(device, vkGetBufferMemoryRequirements)(device, buffer, &requirements);
   VkPhysicalDeviceMemoryProperties memory_properties = {};
   NEXT(found.physical_device, vkGetPhysicalDeviceMemoryProperties)(found.physical_device, &memory_properties);
   const auto find_type = [&](VkMemoryPropertyFlags flags) {
      uint32_t type = 0;
      while (type < memory_properties.memoryTypeCount && (!(requirements.memoryTypeBits >> type & 1) || (memory_properties.memoryTypes[type].propertyFlags & flags) != flags))
         type++;
      return type;
   };
   constexpr VkMemoryPropertyFlags HOST = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   uint32_t type = find_type(HOST | VK_MEMORY_PROPERTY_HOST_CACHED_BIT); // Reads of other memory are slow
   if (type == memory_properties.memoryTypeCount)
      type = find_type(HOST);
   if (type == memory_properties.memoryTypeCount)
      return "there is no memory the CPU can read";
   const VkMemoryAllocateInfo memory_info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = type};
   VkDeviceMemory memory = VK_NULL_HANDLE;
   if (NEXT(device, vkAllocateMemory)(device, &memory_info, nullptr, &memory) != VK_SUCCESS || NEXT(device, vkBindBufferMemory)(device, buffer, memory, 0) != VK_SUCCESS)
      return "the buffer's memory";
   const VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
   VkCommandPool pool = VK_NULL_HANDLE;
   if (NEXT(device, vkCreateCommandPool)(device, &pool_info, nullptr, &pool) != VK_SUCCESS)
      return "vkCreateCommandPool";
   const VkCommandBufferAllocateInfo commands_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer commands = VK_NULL_HANDLE;
   if (NEXT(device, vkAllocateCommandBuffers)(device, &commands_info, &commands) != VK_SUCCESS || found.set_loader_data(device, commands) != VK_SUCCESS)
      return "vkAllocateCommandBuffers";
   const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence = VK_NULL_HANDLE;
   if (NEXT(device, vkCreateFence)(device, &fence_info, nullptr, &fence) != VK_SUCCESS)
      return "vkCreateFence";

   const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   NEXT(commands, vkBeginCommandBuffer)(commands, &begin);
   const VkImage image = swapchain.images[index];
   const auto barrier = NEXT(commands, vkCmdPipelineBarrier);
   const VkImageMemoryBarrier to_copy = MakeBarrier(image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT);
   barrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_copy);
   VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {swapchain.extent.width, swapchain.extent.height, 1}};
   if (probing)
   {
      region.imageOffset = {PROBE_TEXEL, PROBE_TEXEL, 0};
      region.imageExtent = {1, 1, 1};
   }
   NEXT(commands, vkCmdCopyImageToBuffer)(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
   const VkImageMemoryBarrier to_present = MakeBarrier(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0);
   const VkMemoryBarrier to_host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
   barrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, nullptr, 1, &to_present);
   if (NEXT(commands, vkEndCommandBuffer)(commands) != VK_SUCCESS)
      return "vkEndCommandBuffer";
   const std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .waitSemaphoreCount = present.waitSemaphoreCount,
      .pWaitSemaphores = present.pWaitSemaphores,
      .pWaitDstStageMask = stages.data(),
      .commandBufferCount = 1,
      .pCommandBuffers = &commands,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &swapchain.copied[index]};
   if (NEXT(queue, vkQueueSubmit)(queue, 1, &submit, fence) != VK_SUCCESS)
      return "the copy";
   if (probing)
   {
      const size_t slot = kept.size();
      kept.push_back({.extent = swapchain.extent, .format = swapchain.format, .color_space = swapchain.color_space, .pixels = std::vector<uint32_t>(size_t(swapchain.extent.width) * (PROBE_TEXEL + 1))});
      probes++;
      std::thread([=] {
         const bool done = NEXT(device, vkWaitForFences)(device, 1, &fence, VK_TRUE, 5'000'000'000) == VK_SUCCESS;
         const int64_t time = GetMicroseconds();
         void* mapped = nullptr;
         if (done && NEXT(device, vkMapMemory)(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS)
         {
            std::scoped_lock lock(mutex);
            kept[slot].pixels[size_t(kept[slot].extent.width) * PROBE_TEXEL + PROBE_TEXEL] = *static_cast<const uint32_t*>(mapped);
            kept[slot].done = time;
         }
         if (done)
         {
            NEXT(device, vkDestroyFence)(device, fence, nullptr);
            NEXT(device, vkDestroyCommandPool)(device, pool, nullptr);
            NEXT(device, vkDestroyBuffer)(device, buffer, nullptr);
            NEXT(device, vkFreeMemory)(device, memory, nullptr);
         }
         probes--;
      }).detach();
      return nullptr;
   }
   if (NEXT(device, vkWaitForFences)(device, 1, &fence, VK_TRUE, 5'000'000'000) != VK_SUCCESS)
      return "the copy";
   void* mapped = nullptr;
   if (NEXT(device, vkMapMemory)(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS)
      return "vkMapMemory";
   const auto* pixels = static_cast<const uint32_t*>(mapped);
   kept.push_back({.extent = swapchain.extent, .format = swapchain.format, .color_space = swapchain.color_space, .pixels = {pixels, pixels + size / sizeof(uint32_t)}});
   NEXT(device, vkDestroyFence)(device, fence, nullptr);
   NEXT(device, vkDestroyCommandPool)(device, pool, nullptr);
   NEXT(device, vkDestroyBuffer)(device, buffer, nullptr);
   NEXT(device, vkFreeMemory)(device, memory, nullptr);
   return nullptr;
}

void CountPresentId(const VkPresentInfoKHR& present)
{
   const auto* ids = static_cast<const VkPresentIdKHR*>(present.pNext);
   while (ids && ids->sType != VK_STRUCTURE_TYPE_PRESENT_ID_KHR)
      ids = static_cast<const VkPresentIdKHR*>(ids->pNext);
   std::scoped_lock lock(tracking_mutex);
   counts.presents++;
   const uint64_t last = std::exchange(counts.present_id, ids && ids->pPresentIds ? ids->pPresentIds[0] : 0);
   counts.identified_presents += counts.present_id != 0;
   counts.marked_presents += counts.present_id > last && counts.present_id == marked_present;
}

void VKAPI_CALL SetLatencyMarker(VkDevice device, VkSwapchainKHR swapchain, const VkSetLatencyMarkerInfoNV* info)
{
   {
      std::scoped_lock lock(tracking_mutex);
      counts.markers++;
      if (info->marker == VK_LATENCY_MARKER_PRESENT_START_NV)
         marked_present = info->presentID;
   }
   NEXT(device, vkSetLatencyMarkerNV)(device, swapchain, info);
}

VkResult VKAPI_CALL QueuePresent(VkQueue queue, const VkPresentInfoKHR* present)
{
   if (const uint32_t milliseconds = present_milliseconds)
      Sleep(milliseconds);
   VkPresentInfoKHR used = *present;
   CountPresentId(*present);
   if (tracks)
   {
      const VkDevice device = FindDevice(queue).handle;
      std::scoped_lock tracking_lock(tracking_mutex);
      bool is_signaled = true;
      for (uint32_t i = 0; i < present->waitSemaphoreCount; i++)
         is_signaled &= tracked[device].signaled.erase(present->pWaitSemaphores[i]) != 0;
      if (!is_signaled)
      {
         counts.dead_semaphores++;
         NEXT(device, vkDeviceWaitIdle)(device);
         used.waitSemaphoreCount = 0;
         const DriversCall call;
         return NEXT(queue, vkQueuePresentKHR)(queue, &used);
      }
   }
   std::unique_lock lock(mutex);
   if (const auto last = swapchains.find(present->pSwapchains[present->swapchainCount - 1]); last != swapchains.end())
   {
      std::scoped_lock tracking_lock(tracking_mutex);
      counts.last_width = last->second.extent.width;
      if (std::exchange(refuses_after_present, false))
         submits_left = 1;
   }
   const auto swapchain = present->swapchainCount == 1 ? swapchains.find(present->pSwapchains[0]) : swapchains.end();
   const bool keeps = kept.size() < wanted && swapchain != swapchains.end() && swapchain->second.extent.width == wanted_width;
   if (keeps)
   {
      if (const char* const error = Keep(queue, queues.at(queue).family, swapchain->second, *present))
         End(FindDevice(queue), error);
      used.waitSemaphoreCount = 1;
      used.pWaitSemaphores = &swapchain->second.copied[present->pImageIndices[0]];
   }
   lock.unlock();
   const DriversCall call;
   VkResult result = NEXT(queue, vkQueuePresentKHR)(queue, &used);
   if (result == VK_SUCCESS && makes_suboptimal)
      result = VK_SUBOPTIMAL_KHR;
   {
      std::scoped_lock tracking_lock(tracking_mutex);
      driver_results.presents.Add(result);
   }
   if (keeps)
   {
      lock.lock();
      if (!kept.empty())
         kept.back().returned = GetMicroseconds();
   }
   return loses_at_present ? VK_ERROR_DEVICE_LOST : result;
}

VkResult VKAPI_CALL AcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index)
{
   const VkResult result = NEXT(device, vkAcquireNextImageKHR)(device, swapchain, timeout, semaphore, fence, index);
   std::scoped_lock lock(tracking_mutex);
   driver_results.acquires.Add(result);
   return result;
}

VkResult VKAPI_CALL DeviceWaitIdle(VkDevice device)
{
   idles++;
   return NEXT(device, vkDeviceWaitIdle)(device);
}

VkResult VKAPI_CALL CreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* allocator, VkRenderPass* pass)
{
   return refuses_pass.exchange(false) ? VK_ERROR_OUT_OF_HOST_MEMORY : NEXT(device, vkCreateRenderPass)(device, info, allocator, pass);
}

VkResult VKAPI_CALL CreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks* allocator, VkCommandPool* pool)
{
   return refuses_pool.exchange(false) ? VK_ERROR_OUT_OF_HOST_MEMORY : NEXT(device, vkCreateCommandPool)(device, info, allocator, pool);
}

VkResult VKAPI_CALL AllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory)
{
   VkPhysicalDeviceMemoryProperties properties = {};
   const VkPhysicalDevice physical_device = FindDevice(device).physical_device;
   NEXT(physical_device, vkGetPhysicalDeviceMemoryProperties)(physical_device, &properties);
   const VkMemoryPropertyFlags flags = properties.memoryTypes[info->memoryTypeIndex].propertyFlags;
   {
      std::scoped_lock lock(mutex);
      if (refused_flags != 0 && (flags & refused_flags) == refused_flags && info->allocationSize >= refused_size)
      {
         refusals++;
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
   }
   return NEXT(device, vkAllocateMemory)(device, info, allocator, memory);
}

VkBufferUsageFlags GetUsage(const VkBufferCreateInfo& info)
{
   const auto* const usage = FindStructure<VkBufferUsageFlags2CreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR);
   return usage ? VkBufferUsageFlags(usage->usage) : info.usage;
}

VkResult VKAPI_CALL CreateBuffer(VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer)
{
   {
      std::scoped_lock lock(mutex);
      created_usages[info->size] = GetUsage(*info);
   }
   return NEXT(device, vkCreateBuffer)(device, info, allocator, buffer);
}

void VKAPI_CALL GetDeviceBufferRequirements(VkDevice device, const VkDeviceBufferMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   {
      std::scoped_lock lock(mutex);
      asked_usages[info->pCreateInfo->size] = GetUsage(*info->pCreateInfo);
   }
   NEXT(device, vkGetDeviceBufferMemoryRequirements)(device, info, requirements);
}

VkResult VKAPI_CALL CreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer)
{
   return refuses_framebuffer.exchange(false) ? VK_ERROR_OUT_OF_HOST_MEMORY : NEXT(device, vkCreateFramebuffer)(device, info, allocator, framebuffer);
}

void VKAPI_CALL BeginRenderPass(VkCommandBuffer commands, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
{
   if (info->framebuffer == VK_NULL_HANDLE)
      End(FindDevice(commands), "a render pass begins without a framebuffer");
   NEXT(commands, vkCmdBeginRenderPass)(commands, info, contents);
}

VkResult VKAPI_CALL CreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* info, const VkAllocationCallbacks* allocator, VkPipelineLayout* layout)
{
   const VkResult result = NEXT(device, vkCreatePipelineLayout)(device, info, allocator, layout);
   std::scoped_lock lock(layouts_mutex);
   if (result == VK_SUCCESS)
      set_counts[*layout] = info->setLayoutCount;
   return result;
}

void VKAPI_CALL BindPipeline(VkCommandBuffer commands, VkPipelineBindPoint bind_point, VkPipeline pipeline)
{
   if (follows_layouts)
   {
      std::scoped_lock lock(layouts_mutex);
      bound_layouts[{commands, bind_point}].pipeline = pipeline;
   }
   NEXT(commands, vkCmdBindPipeline)(commands, bind_point, pipeline);
}

void FollowSets(VkCommandBuffer commands, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count)
{
   if (!follows_layouts)
      return;
   std::scoped_lock lock(layouts_mutex);
   layout_counts.first_binds += first == 0;
   for (uint32_t i = first; i < first + count; i++)
      bound_layouts[{commands, bind_point}].sets[i] = layout;
}

void FollowCall(VkCommandBuffer commands, VkPipelineBindPoint bind_point)
{
   if (!follows_layouts)
      return;
   std::scoped_lock lock(layouts_mutex);
   const BoundLayouts& bound = bound_layouts[{commands, bind_point}];
   const VkPipelineLayout pipeline_layout = pipeline_layouts[bound.pipeline];
   layout_counts.calls++;
   for (const auto& [index, layout] : bound.sets)
   {
      layout_counts.sets += index < set_counts[pipeline_layout];
      layout_counts.others += index < set_counts[pipeline_layout] && layout != pipeline_layout;
   }
}

void VKAPI_CALL BindDescriptorSets(VkCommandBuffer commands, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet* sets,
   uint32_t offset_count, const uint32_t* offsets)
{
   FollowSets(commands, bind_point, layout, first, count);
   NEXT(commands, vkCmdBindDescriptorSets)(commands, bind_point, layout, first, count, sets, offset_count, offsets);
}

void VKAPI_CALL PushDescriptorSet(VkCommandBuffer commands, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, uint32_t count, const VkWriteDescriptorSet* writes)
{
   FollowSets(commands, bind_point, layout, set, 1);
   reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(FindNext(FindDevice(commands), "vkCmdPushDescriptorSet"))(commands, bind_point, layout, set, count, writes);
}

void VKAPI_CALL PushDescriptorSetKHR(VkCommandBuffer commands, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, uint32_t count, const VkWriteDescriptorSet* writes)
{
   FollowSets(commands, bind_point, layout, set, 1);
   NEXT(commands, vkCmdPushDescriptorSetKHR)(commands, bind_point, layout, set, count, writes);
}

void VKAPI_CALL DrawIndexed(VkCommandBuffer commands, uint32_t count, uint32_t instance_count, uint32_t first, int32_t vertex_offset, uint32_t first_instance)
{
   FollowCall(commands, VK_PIPELINE_BIND_POINT_GRAPHICS);
   NEXT(commands, vkCmdDrawIndexed)(commands, count, instance_count, first, vertex_offset, first_instance);
}

void VKAPI_CALL Draw(VkCommandBuffer commands, uint32_t count, uint32_t instance_count, uint32_t first, uint32_t first_instance)
{
   FollowCall(commands, VK_PIPELINE_BIND_POINT_GRAPHICS);
   NEXT(commands, vkCmdDraw)(commands, count, instance_count, first, first_instance);
}

void VKAPI_CALL Dispatch(VkCommandBuffer commands, uint32_t x, uint32_t y, uint32_t z)
{
   FollowCall(commands, VK_PIPELINE_BIND_POINT_COMPUTE);
   NEXT(commands, vkCmdDispatch)(commands, x, y, z);
}

void VKAPI_CALL SetHdrMetadata(VkDevice device, uint32_t count, const VkSwapchainKHR* handles, const VkHdrMetadataEXT* metadata)
{
   {
      std::scoped_lock lock(tracking_mutex);
      counts.metadata += count;
      counts.max_luminance = metadata[count - 1].maxLuminance;
   }
   NEXT(device, vkSetHdrMetadataEXT)(device, count, handles, metadata);
}

VkResult VKAPI_CALL CreateFence(VkDevice device, const VkFenceCreateInfo* info, const VkAllocationCallbacks* allocator, VkFence* fence)
{
   const VkResult result = NEXT(device, vkCreateFence)(device, info, allocator, fence);
   std::scoped_lock lock(tracking_mutex);
   if (tracks && result == VK_SUCCESS && !(info->flags & VK_FENCE_CREATE_SIGNALED_BIT))
      tracked[device].idle_fences.insert(*fence);
   return result;
}

void VKAPI_CALL DestroyFence(VkDevice device, VkFence fence, const VkAllocationCallbacks* allocator)
{
   {
      std::scoped_lock lock(tracking_mutex);
      tracked[device].idle_fences.erase(fence);
      counts.held_destroys += holds && fence != VK_NULL_HANDLE;
   }
   NEXT(device, vkDestroyFence)(device, fence, allocator);
}

VkResult VKAPI_CALL ResetFences(VkDevice device, uint32_t count, const VkFence* fences)
{
   if (tracks)
   {
      std::scoped_lock lock(tracking_mutex);
      tracked[device].idle_fences.insert(fences, fences + count);
   }
   return NEXT(device, vkResetFences)(device, count, fences);
}

VkResult VKAPI_CALL WaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t timeout)
{
   static thread_local const bool is_watcher = [] {
      PWSTR name = nullptr;
      const bool found = SUCCEEDED(GetThreadDescription(GetCurrentThread(), &name)) && std::wstring_view(name) == L"Luma FG watcher";
      LocalFree(name);
      return found;
   }();
   const VkResult result = NEXT(device, vkWaitSemaphores)(device, info, timeout); // The device isn't really lost: its work has to end before Luma destroys anything
   return loses_frames && is_watcher && result == VK_SUCCESS ? VK_ERROR_DEVICE_LOST : result;
}

VkResult VKAPI_CALL WaitForFences(VkDevice device, uint32_t count, const VkFence* fences, VkBool32 all, uint64_t timeout)
{
   if (loses_at_wait)
      return VK_ERROR_DEVICE_LOST;
   if (holds_shared && timeout != UINT64_MAX)
   {
      std::scoped_lock lock(tracking_mutex);
      if (std::any_of(fences, fences + count, [](VkFence fence) { return shared_fences.contains(fence); }))
         return VK_TIMEOUT;
   }
   if (tracks)
   {
      std::scoped_lock lock(tracking_mutex);
      for (uint32_t i = 0; i < count; i++)
      {
         if (tracked[device].idle_fences.contains(fences[i]))
         {
            counts.dead_waits++;
            return VK_TIMEOUT;
         }
      }
      if (holds && std::any_of(fences, fences + count, [](VkFence fence) { return !app_fences.contains(fence); }))
      {
         counts.held_waits++;
         counts.endless_waits += timeout == UINT64_MAX;
         return VK_TIMEOUT;
      }
   }
   return NEXT(device, vkWaitForFences)(device, count, fences, all, timeout);
}

VkResult VKAPI_CALL BeginCommandBuffer(VkCommandBuffer commands, const VkCommandBufferBeginInfo* info)
{
   if (tracks)
   {
      const VkDevice device = FindDevice(commands).handle;
      std::scoped_lock lock(tracking_mutex);
      tracked[device].recorded_moves.erase(commands);
   }
   return NEXT(commands, vkBeginCommandBuffer)(commands, info);
}

void VKAPI_CALL PipelineBarrier(VkCommandBuffer commands, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags, uint32_t memory_count,
   const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images)
{
   if (tracks)
   {
      const VkDevice device = FindDevice(commands).handle;
      std::scoped_lock lock(tracking_mutex);
      for (const VkImageMemoryBarrier* image = images; image != images + image_count; image++)
      {
         if (image->srcQueueFamilyIndex != image->dstQueueFamilyIndex)
            tracked[device].recorded_moves[commands].emplace_back(image->image, image->srcQueueFamilyIndex, image->dstQueueFamilyIndex);
      }
   }
   NEXT(commands, vkCmdPipelineBarrier)(commands, from, to, flags, memory_count, memory, buffer_count, buffers, image_count, images);
}

VkResult VKAPI_CALL ImportSemaphore(VkDevice device, const VkImportSemaphoreWin32HandleInfoKHR* info)
{
   {
      std::scoped_lock lock(tracking_mutex);
      imported.insert(info->semaphore);
   }
   return NEXT(device, vkImportSemaphoreWin32HandleKHR)(device, info);
}

VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
{
   if (fence)
   {
      std::scoped_lock lock(tracking_mutex);
      if (!imported.empty() && std::any_of(submits, submits + count, [](const VkSubmitInfo& submit) {
             return std::any_of(submit.pSignalSemaphores, submit.pSignalSemaphores + submit.signalSemaphoreCount, [](VkSemaphore semaphore) { return imported.contains(semaphore); });
          }))
         shared_fences.insert(fence);
   }
   if (!tracks)
   {
      const VkResult result = NEXT(queue, vkQueueSubmit)(queue, count, submits, fence);
      return loses_at_submit ? VK_ERROR_DEVICE_LOST : result;
   }
   std::unique_lock lock(mutex);
   const auto [device, family] = queues.at(queue);
   lock.unlock();
   std::scoped_lock tracking_lock(tracking_mutex);
   counts.submits++;
   if (const DWORD user = queue_user)
      counts.overlaps += user != GetCurrentThreadId();
   if (submits_left > 0 && --submits_left == 0)
   {
      counts.refused_submits++;
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   const VkResult result = NEXT(queue, vkQueueSubmit)(queue, count, submits, fence);
   if (result != VK_SUCCESS)
      return result;
   Tracked& own = tracked[device];
   own.idle_fences.erase(fence);
   for (const VkSubmitInfo* submit = submits; submit != submits + count; submit++)
   {
      for (uint32_t i = 0; i < submit->waitSemaphoreCount; i++)
         own.signaled.erase(submit->pWaitSemaphores[i]);
      own.signaled.insert(submit->pSignalSemaphores, submit->pSignalSemaphores + submit->signalSemaphoreCount);
      for (uint32_t i = 0; i < submit->commandBufferCount; i++)
      {
         for (const Move& move : own.recorded_moves[submit->pCommandBuffers[i]])
         {
            if (std::get<1>(move) == family)
               own.released.insert(move);
            else if (const auto found = own.released.find(move); std::get<2>(move) == family && found != own.released.end())
            {
               own.released.erase(found);
               counts.moves++;
            }
         }
      }
   }
   return result;
}

// LUMA_TEST_SLOW_PIPELINES: how many milliseconds more each of DXVK's optimized pipelines takes than the last one, as on a busy PC. Its workers make
// them, and the libraries.
VkResult VKAPI_CALL CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* allocator,
   VkPipeline* pipelines)
{
   static const DWORD milliseconds = [] {
      char text[16] = "";
      GetEnvironmentVariableA("LUMA_TEST_SLOW_PIPELINES", text, sizeof(text));
      return DWORD(atoi(text));
   }();
   static thread_local const bool is_dxvk_worker = [] {
      PWSTR name = nullptr;
      const bool found = SUCCEEDED(GetThreadDescription(GetCurrentThread(), &name)) && std::wstring_view(name).starts_with(L"dxvk-shader");
      LocalFree(name);
      return found;
   }();
   const bool is_linked = FindStructure<VkPipelineLibraryCreateInfoKHR>(infos->pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) != nullptr;
   const bool is_library = FindStructure<VkGraphicsPipelineLibraryCreateInfoEXT>(infos->pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) != nullptr;
   if (milliseconds != 0 && is_dxvk_worker && !is_linked && !is_library)
   {
      static std::atomic<DWORD> made = 0;
      Sleep(milliseconds * ++made);
   }
   const VkResult result = NEXT(device, vkCreateGraphicsPipelines)(device, cache, count, infos, allocator, pipelines);
   std::scoped_lock lock(layouts_mutex);
   for (uint32_t i = 0; result == VK_SUCCESS && i < count; i++)
      pipeline_layouts[pipelines[i]] = infos[i].layout;
   return result;
}

VkResult VKAPI_CALL CreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo* infos, const VkAllocationCallbacks* allocator,
   VkPipeline* pipelines)
{
   {
      std::scoped_lock lock(mutex);
      if (shared_module != VK_NULL_HANDLE && infos[0].stage.module == shared_module)
      {
         if (shared_count++ > 0)
         {
            pipelines[0] = shared_pipeline;
            return VK_SUCCESS;
         }
         const VkResult result = NEXT(device, vkCreateComputePipelines)(device, cache, 1, infos, allocator, pipelines);
         shared_pipeline = pipelines[0];
         shared_device = device;
         return result;
      }
   }
   const VkResult result = NEXT(device, vkCreateComputePipelines)(device, cache, count, infos, allocator, pipelines);
   std::scoped_lock lock(layouts_mutex);
   for (uint32_t i = 0; result == VK_SUCCESS && i < count; i++)
      pipeline_layouts[pipelines[i]] = infos[i].layout;
   return result;
}

void VKAPI_CALL DestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks* allocator)
{
   {
      std::scoped_lock lock(mutex);
      if (shared_count > 0 && device == shared_device && pipeline == shared_pipeline && --shared_count > 0)
         return;
   }
   if (pipeline != VK_NULL_HANDLE)
      CountHeldDestroy();
   NEXT(device, vkDestroyPipeline)(device, pipeline, allocator);
}

void VKAPI_CALL GetQueueFamilies(VkPhysicalDevice physical_device, uint32_t* count, VkQueueFamilyProperties* properties)
{
   NEXT(physical_device, vkGetPhysicalDeviceQueueFamilyProperties)(physical_device, count, properties);
   for (uint32_t i = 0; properties && hides_compute && i < *count; i++)
   {
      if (!(properties[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
         properties[i].queueFlags &= ~VkQueueFlags(VK_QUEUE_COMPUTE_BIT);
   }
}

VkResult VKAPI_CALL GetSurfaceSupport(VkPhysicalDevice physical_device, uint32_t family, VkSurfaceKHR surface, VkBool32* supported)
{
   const VkResult result = NEXT(physical_device, vkGetPhysicalDeviceSurfaceSupportKHR)(physical_device, family, surface, supported);
   if (refuses_surfaces)
      *supported = VK_FALSE;
   return result;
}

void TellExtent(VkSurfaceCapabilitiesKHR& capabilities)
{
   if (const uint64_t told = surface_extent.exchange(0); told != 0)
      capabilities.currentExtent = capabilities.minImageExtent = capabilities.maxImageExtent = {uint32_t(told >> 32), uint32_t(told)};
}

VkResult VKAPI_CALL GetSurfaceCapabilities(VkPhysicalDevice physical_device, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* capabilities)
{
   const VkResult result = NEXT(physical_device, vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(physical_device, surface, capabilities);
   TellExtent(*capabilities);
   return result;
}

VkResult VKAPI_CALL GetSurfaceCapabilities2(VkPhysicalDevice physical_device, const VkPhysicalDeviceSurfaceInfo2KHR* surface, VkSurfaceCapabilities2KHR* capabilities)
{
   const VkResult result = NEXT(physical_device, vkGetPhysicalDeviceSurfaceCapabilities2KHR)(physical_device, surface, capabilities);
   TellExtent(capabilities->surfaceCapabilities);
   return result;
}

VkResult VKAPI_CALL GetSurfaceFormats(VkPhysicalDevice physical_device, VkSurfaceKHR surface, uint32_t* count, VkSurfaceFormatKHR* formats)
{
   const auto next = NEXT(physical_device, vkGetPhysicalDeviceSurfaceFormatsKHR);
   if (surface_formats == SurfaceFormats::Real)
      return next(physical_device, surface, count, formats);
   uint32_t real_count = 0;
   next(physical_device, surface, &real_count, nullptr);
   std::vector<VkSurfaceFormatKHR> found(real_count);
   next(physical_device, surface, &real_count, found.data());
   const bool has_float = std::ranges::contains(found, VK_FORMAT_R16G16B16A16_SFLOAT, &VkSurfaceFormatKHR::format); // AMD's has it with the display's HDR alone
   std::erase_if(found, [](const VkSurfaceFormatKHR& format) { return format.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR; });
   if (surface_formats == SurfaceFormats::Hdr)
   {
      found.push_back({VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT});
      if (has_float)
         found.push_back({VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT});
   }
   if (!formats)
   {
      *count = uint32_t(found.size());
      return VK_SUCCESS;
   }
   *count = std::min(*count, uint32_t(found.size()));
   std::copy_n(found.begin(), *count, formats);
   return *count < found.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult VKAPI_CALL GetSurfaceFormats2(VkPhysicalDevice physical_device, const VkPhysicalDeviceSurfaceInfo2KHR* surface, uint32_t* count, VkSurfaceFormat2KHR* formats)
{
   std::vector<VkSurfaceFormatKHR> found(formats ? *count : 0);
   const VkResult result = GetSurfaceFormats(physical_device, surface->surface, count, formats ? found.data() : nullptr);
   for (uint32_t i = 0; formats && i < *count; i++)
      formats[i].surfaceFormat = found[i];
   return result;
}

VkResult VKAPI_CALL AcquireExclusive(VkDevice, VkSwapchainKHR)
{
   exclusives++;
   return VK_SUCCESS;
}

VkResult VKAPI_CALL ReleaseExclusive(VkDevice, VkSwapchainKHR)
{
   return VK_SUCCESS;
}

VkResult VKAPI_CALL GetFault(VkDevice device, VkDeviceFaultCountsEXT* fault_counts, VkDeviceFaultInfoEXT* info)
{
   // A device that is really lost has the driver's own report
   if (!loses_at_present && !loses_at_wait && NEXT(device, vkDeviceWaitIdle)(device) == VK_ERROR_DEVICE_LOST)
   {
      const auto get_fault = NEXT(device, vkGetDeviceFaultInfoEXT);
      return get_fault ? get_fault(device, fault_counts, info) : VK_ERROR_FEATURE_NOT_PRESENT;
   }
   if (info)
   {
      strcpy_s(info->description, "the layer's fault");
      info->pAddressInfos[0] = {VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT, fault_address, 0x1000};
      info->pVendorInfos[0] = {"the layer's code", 7, 9};
   }
   fault_counts->addressInfoCount = 1;
   fault_counts->vendorInfoCount = 1;
   return VK_SUCCESS;
}

bool HasOption(const char* name)
{
   return GetEnvironmentVariableA(name, nullptr, 0) != 0;
}

template <typename T>
T* FindInChain(void* chain, VkStructureType type)
{
   for (auto* entry = static_cast<VkBaseOutStructure*>(chain); entry; entry = entry->pNext)
   {
      if (entry->sType == type)
         return reinterpret_cast<T*>(entry);
   }
   return nullptr;
}

// This is for the shaders that DXVK 3.2.1 makes with AMD's ID: it pushes the addresses of constant buffers (LowerInBoundsCbvToBda). By the ID it also:
// - uses a descriptor buffer and no descriptor heaps by default
// - copies depth stencil targets and makes mips by draws, not by dispatches
// - leaves out its workarounds for NVIDIA's driver: resolves in render passes, integers to floats before 580, present_id2 before 595
// Core binds the game's sets again for its replaced shaders by it (VulkanCommands.hpp's BindSets), follows the game for that in Publishing too, and handles
// shader objects as on AMD's driver (VulkanShaderObjects.cpp).
// The compiler, the memory and the vendor's ID, by which DXVK has D3D9's quirks, stay NVIDIA's.
void SetDriver(VkPhysicalDeviceProperties2* properties)
{
   if (auto* driver = FindInChain<VkPhysicalDeviceDriverProperties>(properties, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES))
      driver->driverID = VK_DRIVER_ID_AMD_PROPRIETARY;
   if (auto* all = FindInChain<VkPhysicalDeviceVulkan12Properties>(properties, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES))
      all->driverID = VK_DRIVER_ID_AMD_PROPRIETARY;
}

void HideMultiDraw(VkPhysicalDeviceFeatures2* features)
{
   if (auto* multi_draw = FindInChain<VkPhysicalDeviceMultiDrawFeaturesEXT>(features, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTI_DRAW_FEATURES_EXT))
      multi_draw->multiDraw = VK_FALSE;
}

void VKAPI_CALL GetProperties2(VkPhysicalDevice physical_device, VkPhysicalDeviceProperties2* properties)
{
   NEXT(physical_device, vkGetPhysicalDeviceProperties2)(physical_device, properties);
   SetDriver(properties);
}

void VKAPI_CALL GetProperties2KHR(VkPhysicalDevice physical_device, VkPhysicalDeviceProperties2* properties)
{
   NEXT(physical_device, vkGetPhysicalDeviceProperties2KHR)(physical_device, properties);
   SetDriver(properties);
}

void VKAPI_CALL GetFeatures2(VkPhysicalDevice physical_device, VkPhysicalDeviceFeatures2* features)
{
   NEXT(physical_device, vkGetPhysicalDeviceFeatures2)(physical_device, features);
   HideMultiDraw(features);
}

void VKAPI_CALL GetFeatures2KHR(VkPhysicalDevice physical_device, VkPhysicalDeviceFeatures2* features)
{
   NEXT(physical_device, vkGetPhysicalDeviceFeatures2KHR)(physical_device, features);
   HideMultiDraw(features);
}
} // namespace

PFN_vkVoidFunction FindOwn(const char* name)
{
   static const bool amd_driver = HasOption("LUMA_LAYER_AMD_DRIVER"), no_multi_draw = HasOption("LUMA_LAYER_NO_MULTI_DRAW");
#define OWN(vulkan, function)      \
   if (strcmp(name, #vulkan) == 0) \
      return reinterpret_cast<PFN_vkVoidFunction>(&function);
   OWN(vkGetDeviceQueue, GetDeviceQueue)
   OWN(vkGetDeviceQueue2, GetDeviceQueue2)
   OWN(vkCreateSwapchainKHR, CreateSwapchain)
   OWN(vkGetSwapchainImagesKHR, GetSwapchainImages)
   OWN(vkDestroySwapchainKHR, DestroySwapchain)
   OWN(vkQueuePresentKHR, QueuePresent)
   OWN(vkAcquireNextImageKHR, AcquireNextImage)
   OWN(vkDeviceWaitIdle, DeviceWaitIdle)
   OWN(vkCreateRenderPass, CreateRenderPass)
   OWN(vkCreateCommandPool, CreateCommandPool)
   OWN(vkAllocateMemory, AllocateMemory)
   OWN(vkCreateBuffer, CreateBuffer)
   OWN(vkGetDeviceBufferMemoryRequirements, GetDeviceBufferRequirements)
   OWN(vkCreateFramebuffer, CreateFramebuffer)
   OWN(vkCmdBeginRenderPass, BeginRenderPass)
   OWN(vkCreatePipelineLayout, CreatePipelineLayout)
   OWN(vkCmdBindPipeline, BindPipeline)
   OWN(vkCmdBindDescriptorSets, BindDescriptorSets)
   OWN(vkCmdPushDescriptorSet, PushDescriptorSet)
   OWN(vkCmdPushDescriptorSetKHR, PushDescriptorSetKHR)
   OWN(vkCmdDrawIndexed, DrawIndexed)
   OWN(vkCmdDraw, Draw)
   OWN(vkCmdDispatch, Dispatch)
   OWN(vkSetHdrMetadataEXT, SetHdrMetadata)
   OWN(vkSetLatencyMarkerNV, SetLatencyMarker)
   OWN(vkCreateFence, CreateFence)
   OWN(vkDestroyFence, DestroyFence)
   OWN(vkDestroyCommandPool, DestroyCommandPool)
   OWN(vkDestroySemaphore, DestroySemaphore)
   OWN(vkDestroyFramebuffer, DestroyFramebuffer)
   OWN(vkDestroyRenderPass, DestroyRenderPass)
   OWN(vkDestroyImageView, DestroyImageView)
   OWN(vkDestroyDescriptorPool, DestroyDescriptorPool)
   OWN(vkDestroyBuffer, DestroyBuffer)
   OWN(vkFreeMemory, FreeMemory)
   OWN(vkResetFences, ResetFences)
   OWN(vkWaitForFences, WaitForFences)
   OWN(vkWaitSemaphores, WaitSemaphores)
   OWN(vkBeginCommandBuffer, BeginCommandBuffer)
   OWN(vkCmdPipelineBarrier, PipelineBarrier)
   OWN(vkQueueSubmit, QueueSubmit)
   OWN(vkImportSemaphoreWin32HandleKHR, ImportSemaphore)
   OWN(vkCreateGraphicsPipelines, CreateGraphicsPipelines)
   OWN(vkCreateComputePipelines, CreateComputePipelines)
   OWN(vkDestroyPipeline, DestroyPipeline)
   OWN(vkGetPhysicalDeviceQueueFamilyProperties, GetQueueFamilies)
   OWN(vkGetPhysicalDeviceSurfaceSupportKHR, GetSurfaceSupport)
   OWN(vkGetPhysicalDeviceSurfaceCapabilitiesKHR, GetSurfaceCapabilities)
   OWN(vkGetPhysicalDeviceSurfaceCapabilities2KHR, GetSurfaceCapabilities2)
   OWN(vkGetPhysicalDeviceSurfaceFormatsKHR, GetSurfaceFormats)
   OWN(vkGetPhysicalDeviceSurfaceFormats2KHR, GetSurfaceFormats2)
   OWN(vkAcquireFullScreenExclusiveModeEXT, AcquireExclusive)
   OWN(vkReleaseFullScreenExclusiveModeEXT, ReleaseExclusive)
   OWN(vkGetDeviceFaultInfoEXT, GetFault)
   if (amd_driver)
   {
      OWN(vkGetPhysicalDeviceProperties2, GetProperties2)
      OWN(vkGetPhysicalDeviceProperties2KHR, GetProperties2KHR)
   }
   if (no_multi_draw)
   {
      OWN(vkGetPhysicalDeviceFeatures2, GetFeatures2)
      OWN(vkGetPhysicalDeviceFeatures2KHR, GetFeatures2KHR)
   }
#undef OWN
   return nullptr;
}

void OnDestroyDevice(const Device& device)
{
   {
      std::scoped_lock lock(mutex);
      for (const auto& [handle, swapchain] : swapchains)
      {
         if (swapchain.device == device.handle)
            DestroySemaphores(swapchain);
      }
      std::erase_if(swapchains, [&](const auto& entry) { return entry.second.device == device.handle; });
      std::erase_if(queues, [&](const auto& entry) { return entry.second.device == device.handle; });
      if (shared_device == device.handle)
      {
         shared_device = VK_NULL_HANDLE;
         shared_module = VK_NULL_HANDLE;
         shared_count = 0;
      }
   }
   std::scoped_lock lock(tracking_mutex);
   tracked.erase(device.handle);
}

EXPORT void Capture(uint32_t count, uint32_t width)
{
   while (probes != 0)
      Sleep(1);
   std::scoped_lock lock(mutex);
   kept.clear();
   wanted = count;
   wanted_width = width;
}

EXPORT uint32_t CountIdles()
{
   return idles;
}

EXPORT void RefusePass()
{
   refuses_pass = true;
}

EXPORT void RefusePool()
{
   refuses_pool = true;
}

EXPORT void RefuseMemory(VkMemoryPropertyFlags flags, VkDeviceSize size)
{
   std::scoped_lock lock(mutex);
   refused_flags = flags;
   refused_size = size;
   refusals = 0;
}

EXPORT uint32_t CountRefusals()
{
   std::scoped_lock lock(mutex);
   return refusals;
}

EXPORT void GetBufferUsage(VkDeviceSize size, VkBufferUsageFlags* created, VkBufferUsageFlags* asked)
{
   std::scoped_lock lock(mutex);
   *created = created_usages[size];
   *asked = asked_usages[size];
}

EXPORT void RefuseFramebuffer()
{
   refuses_framebuffer = true;
}

EXPORT void Track()
{
   tracks = true;
}

EXPORT void RefuseSubmit(uint32_t call)
{
   std::scoped_lock lock(tracking_mutex);
   submits_left = call;
   refuses_after_present = false;
}

EXPORT void RefuseSubmitAfterPresent()
{
   std::scoped_lock lock(tracking_mutex);
   refuses_after_present = true;
}

EXPORT void Hold(bool hold, const VkFence* fences, uint32_t count)
{
   std::scoped_lock lock(tracking_mutex);
   holds = hold;
   app_fences = std::set<VkFence>(fences, fences + count);
}

EXPORT bool HasSwapchain(VkSwapchainKHR swapchain)
{
   std::scoped_lock lock(mutex);
   return swapchains.contains(swapchain);
}

EXPORT void TakeResults(DriverResults* results)
{
   std::scoped_lock lock(tracking_mutex);
   *results = std::exchange(driver_results, {});
}

EXPORT void MakeSuboptimal(bool suboptimal)
{
   makes_suboptimal = suboptimal;
}

EXPORT void SlowPresents(uint32_t milliseconds)
{
   present_milliseconds = milliseconds;
}

EXPORT void RefuseSurfaces(bool refuse)
{
   refuses_surfaces = refuse;
}

EXPORT void GetCounts(LayerCounts* current)
{
   std::scoped_lock lock(tracking_mutex);
   *current = counts;
}

EXPORT void GetCreated(VkSwapchainCreateInfoKHR* info)
{
   std::scoped_lock lock(mutex);
   *info = last_created;
}

EXPORT void GetCreatedChain(CreatedChain* chain)
{
   std::scoped_lock lock(mutex);
   *chain = last_chain;
}

EXPORT void SetSurfaceExtent(VkExtent2D extent)
{
   surface_extent = uint64_t(extent.width) << 32 | extent.height;
}

EXPORT void SetFormats(SurfaceFormats formats)
{
   surface_formats = formats;
}

EXPORT void SetReused(VkSwapchainKHR swapchain, const VkImage* images, uint32_t count)
{
   std::scoped_lock lock(mutex);
   swapchains.at(swapchain).reused.assign(images, images + count);
}

EXPORT uint32_t CountExclusive()
{
   return exclusives;
}

EXPORT void FollowLayouts(bool follow, LayoutCounts* current)
{
   std::scoped_lock lock(layouts_mutex);
   if (current)
      *current = layout_counts;
   layout_counts = {};
   bound_layouts.clear();
   follows_layouts = follow;
}

EXPORT void LoseDevice(bool at_present)
{
   (at_present ? loses_at_present : loses_at_wait) = true;
}

EXPORT void LoseDeviceAtSubmit()
{
   loses_at_submit = true;
}

EXPORT void SetQueueUser(bool uses)
{
   queue_user = uses ? GetCurrentThreadId() : 0;
}

EXPORT void SetFaultAddress(VkDeviceAddress address)
{
   fault_address = address;
}

EXPORT void HoldShared(bool hold)
{
   holds_shared = hold;
}

EXPORT void LoseFrames()
{
   loses_frames = true;
}

EXPORT void HideCompute()
{
   hides_compute = true;
}

EXPORT void SharePipelines(VkShaderModule module)
{
   std::scoped_lock lock(mutex);
   shared_module = module;
}

EXPORT bool HasExtension(const char* name)
{
   const VkPhysicalDevice physical_device = GetLastDevice().physical_device;
   const auto enumerate = NEXT(physical_device, vkEnumerateDeviceExtensionProperties);
   uint32_t count = 0;
   enumerate(physical_device, nullptr, &count, nullptr);
   std::vector<VkExtensionProperties> found(count);
   enumerate(physical_device, nullptr, &count, found.data());
   return std::ranges::any_of(found, [&](const VkExtensionProperties& extension) { return strcmp(extension.extensionName, name) == 0; });
}

EXPORT void SetDriversWork(void (*work)())
{
   drivers_work = work;
}

EXPORT bool SetMessenger(PFN_vkDebugUtilsMessengerCallbackEXT callback)
{
   static VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
   static VkInstance instance = VK_NULL_HANDLE; // The messenger's: the app can have another one by the time it's destroyed
   if (callback)
      instance = GetLastDevice().instance;
   const auto create = NEXT(instance, vkCreateDebugUtilsMessengerEXT);
   const auto destroy = NEXT(instance, vkDestroyDebugUtilsMessengerEXT);
   if (!create || !destroy)
      return false;
   destroy(instance, std::exchange(messenger, VK_NULL_HANDLE), nullptr);
   const VkDebugUtilsMessengerCreateInfoEXT info = {
      .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT, .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT, .pfnUserCallback = callback};
   return !callback || create(instance, &info, nullptr, &messenger) == VK_SUCCESS;
}

EXPORT bool GetPresented(uint32_t index, PresentedImage* image)
{
   while (probes != 0)
      Sleep(1);
   std::scoped_lock lock(mutex);
   if (index >= kept.size())
      return false;
   *image = {.extent = kept[index].extent, .format = kept[index].format, .color_space = kept[index].color_space, .pixels = kept[index].pixels.data(), .returned = (std::max)(kept[index].returned, kept[index].done)};
   return true;
}
