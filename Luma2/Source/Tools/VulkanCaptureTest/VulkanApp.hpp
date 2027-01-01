#pragma once

// What the Vulkan test apps do in the same way: the way to a device, its simple objects, and the end. Included by an app's only source file. An app has
// one instance, and one device at a time.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <Windows.h>
#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include "GpuLock.hpp"
#include "Validation.hpp"

// ---- The functions ----

// Vulkan 1.0's and the swapchain's. An app declares and loads the others it uses in the same way.
// clang-format off
#define VK_INSTANCE_FUNCTIONS(X) \
   X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceFeatures) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
   X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
   X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkCreateWin32SurfaceKHR) X(vkDestroySurfaceKHR) \
   X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define VK_DEVICE_FUNCTIONS(X) \
   X(vkDestroyDevice) X(vkDeviceWaitIdle) X(vkGetDeviceQueue) X(vkQueueWaitIdle) X(vkQueueSubmit) X(vkQueuePresentKHR) \
   X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) \
   X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) \
   X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkCreateBufferView) X(vkDestroyBufferView) \
   X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkCreateSampler) X(vkDestroySampler) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
   X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
   X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
   X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
   X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline) \
   X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkGetQueryPoolResults) X(vkCreateSemaphore) X(vkDestroySemaphore) \
   X(vkCreateFence) X(vkDestroyFence) X(vkGetFenceStatus) X(vkWaitForFences) X(vkResetFences) \
   X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
   X(vkCmdBeginRenderPass) X(vkCmdNextSubpass) X(vkCmdEndRenderPass) X(vkCmdExecuteCommands) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) \
   X(vkCmdPushConstants) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetLineWidth) \
   X(vkCmdSetBlendConstants) X(vkCmdSetStencilReference) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawIndexedIndirect) X(vkCmdDispatch) \
   X(vkCmdDispatchIndirect) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) \
   X(vkCmdClearDepthStencilImage) X(vkCmdClearAttachments) X(vkCmdFillBuffer) X(vkCmdCopyImage) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) \
   X(vkCmdBlitImage) X(vkCmdResolveImage)
// clang-format on
#define DECLARE(name) inline PFN_##name name = nullptr;
#define LOAD_DEVICE(name) name = reinterpret_cast<PFN_##name>(GetDeviceFunction(#name));
inline PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
VK_INSTANCE_FUNCTIONS(DECLARE)
VK_DEVICE_FUNCTIONS(DECLARE)

// ---- The state and the reports ----

inline HMODULE vulkan = nullptr; // The vulkan-1.dll the app sees: Luma's when it was loaded before
inline bool imports_functions = false; // The device's functions are vulkan-1.dll's exports, as for an app that imports them (DOOM)
inline VkInstance instance = VK_NULL_HANDLE;
inline VkPhysicalDevice physical_device = VK_NULL_HANDLE;
inline VkDevice device = VK_NULL_HANDLE;
inline std::atomic<int> validation_errors = 0;
inline int failures = 0;
inline std::atomic<bool> quit = false; // Its stdin closed
inline std::vector<std::function<void()>> cleanup; // What DestroyDevice destroys, the last one first

[[noreturn]] inline void Fail(const char* what, long long code)
{
   printf("FAILED: %s (%lld, 0x%08X)\n", what, code, uint32_t(code));
   fflush(stdout);
   TerminateProcess(GetCurrentProcess(), 1); // Nothing more goes to a device that may be lost
   std::unreachable();
}

inline void Check(VkResult result, const char* what)
{
   if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
      Fail(what, result);
}

inline void Report(bool passed, const std::string& what, const std::string& detail = {})
{
   printf("  %s %s%s%s\n", passed ? "ok  " : "FAIL", what.c_str(), detail.empty() ? "" : ": ", detail.c_str());
   fflush(stdout);
   failures += !passed;
}

// For the callbacks: the app's own errors and Luma's
inline void PrintValidationError(const VkDebugUtilsMessengerCallbackDataEXT& data, const char* text, const char* callers = nullptr)
{
   if (++validation_errors <= 12)
      printf("  FAIL validation, %s: %.900s\n%s%s%s", data.pMessageIdName ? data.pMessageIdName : "", text, callers ? "    called by " : "", callers ? callers : "", callers ? "\n" : "");
   fflush(stdout);
}

inline void ReportValidationError(const VkDebugUtilsMessengerCallbackDataEXT& data, const char* text, const char* callers = nullptr)
{
   PrintValidationError(data, text, callers);
   EndAtValidationError(data);
}

inline VkBool32 VKAPI_CALL OnMessage(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   ReportValidationError(*data, data->pMessage);
   return VK_FALSE;
}

// ---- The way to a device ----

constexpr const char* VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation";

// `on_message` gets the errors of the validation layer, which a null one leaves out. Without `layers` that's the only one.
inline void CreateInstance(const char* name, uint32_t version, PFN_vkDebugUtilsMessengerCallbackEXT on_message, std::vector<const char*> layers = {}, std::vector<const char*> extensions = {})
{
   RequireGpuLock();
   // Not for the updater that NGX starts: who reads the app's output would wait for its end too, seconds after the app's
   for (const DWORD handle : {STD_OUTPUT_HANDLE, STD_ERROR_HANDLE})
      SetHandleInformation(GetStdHandle(handle), HANDLE_FLAG_INHERIT, 0);
   if (sizeof(void*) == 4 && on_message)
   {
      printf("  no validation: the SDK has no 32 bit layer\n");
      on_message = nullptr;
      std::erase_if(layers, [](const char* layer) { return strcmp(layer, VALIDATION_LAYER) == 0; });
   }
   vulkan = LoadLibraryW(L"vulkan-1.dll");
   if (!vulkan)
      Fail("vulkan-1.dll", GetLastError());
   vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vulkan, "vkGetInstanceProcAddr"));
   if (layers.empty() && on_message)
      layers.push_back(VALIDATION_LAYER);
   extensions.insert(extensions.end(), {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME});
   if (on_message)
      extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
   const VkDebugUtilsMessengerCreateInfoEXT messenger = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
      .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
      .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
      .pfnUserCallback = on_message};
   const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = name, .apiVersion = version};
   const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pNext = on_message ? &messenger : nullptr,
      .pApplicationInfo = &application,
      .enabledLayerCount = uint32_t(layers.size()),
      .ppEnabledLayerNames = layers.data(),
      .enabledExtensionCount = uint32_t(extensions.size()),
      .ppEnabledExtensionNames = extensions.data()};
   Check(reinterpret_cast<PFN_vkCreateInstance>(vkGetInstanceProcAddr(nullptr, "vkCreateInstance"))(&info, nullptr, &instance), "vkCreateInstance");
#define LOAD_INSTANCE(name)                                                     \
   name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name)); \
   if (!name)                                                                   \
      Fail(#name, 0);
   VK_INSTANCE_FUNCTIONS(LOAD_INSTANCE)
   if (!on_message)
      return;
   const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
   VkDebugUtilsMessengerEXT handle = VK_NULL_HANDLE;
   Check(create(instance, &messenger, nullptr, &handle), "vkCreateDebugUtilsMessengerEXT");
}

// "nvidia" or "amd"
inline void FindGpu(const char* name)
{
   uint32_t count = 8;
   VkPhysicalDevice gpus[8] = {};
   vkEnumeratePhysicalDevices(instance, &count, gpus);
   for (const VkPhysicalDevice gpu : std::span(gpus, count))
   {
      VkPhysicalDeviceProperties properties = {};
      vkGetPhysicalDeviceProperties(gpu, &properties);
      if (properties.vendorID == (strcmp(name, "amd") == 0 ? 0x1002u : 0x10DEu))
         physical_device = gpu;
   }
   if (!physical_device)
      Fail("the gpu of this mode isn't here", count);
}

inline bool HasExtension(const char* name)
{
   uint32_t count = 0;
   vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, nullptr);
   std::vector<VkExtensionProperties> properties(count);
   vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, properties.data());
   return std::ranges::any_of(properties, [&](const VkExtensionProperties& extension) { return strcmp(extension.extensionName, name) == 0; });
}

// The first family with a queue for `flags` and without `others`, UINT32_MAX without one
inline uint32_t FindFamily(VkQueueFlags flags, VkQueueFlags others = 0)
{
   uint32_t count = 16;
   VkQueueFamilyProperties families[16] = {};
   vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &count, families);
   for (uint32_t i = 0; i < count; i++)
   {
      if ((families[i].queueFlags & flags) && !(families[i].queueFlags & others))
         return i;
   }
   return UINT32_MAX;
}

inline uint32_t FindGraphicsFamily()
{
   return FindFamily(VK_QUEUE_GRAPHICS_BIT);
}

inline uint32_t FindComputeFamily()
{
   return FindFamily(VK_QUEUE_COMPUTE_BIT, VK_QUEUE_GRAPHICS_BIT);
}

inline VkDeviceQueueCreateInfo GetQueueInfo(uint32_t family)
{
   static constexpr float PRIORITY = 1.f;
   return {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &PRIORITY};
}

inline PFN_vkVoidFunction GetDeviceFunction(const char* name)
{
   const PFN_vkVoidFunction function = imports_functions ? reinterpret_cast<PFN_vkVoidFunction>(GetProcAddress(vulkan, name)) : vkGetDeviceProcAddr(device, name);
   if (!function)
      Fail(name, 0);
   return function;
}

inline void CreateDevice(const VkDeviceCreateInfo& info)
{
   Check(vkCreateDevice(physical_device, &info, nullptr, &device), "vkCreateDevice");
   VK_DEVICE_FUNCTIONS(LOAD_DEVICE)
}

inline VkQueue GetQueue(uint32_t family)
{
   VkQueue queue = VK_NULL_HANDLE;
   vkGetDeviceQueue(device, family, 0, &queue);
   return queue;
}

// ---- The window ----

// Small, never the active one and not in the taskbar. SW_HIDE where nobody has to look at it.
inline HWND CreateAppWindow(const wchar_t* title, uint32_t width, uint32_t height, int show = SW_SHOWNOACTIVATE, DWORD style = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW)
{
   const WNDCLASSW window_class = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = L"LumaVulkanTest"};
   RegisterClassW(&window_class); // Fails for the second window, whose class is there
   const HWND window = CreateWindowExW(style, window_class.lpszClassName, title, WS_POPUP, 0, 0, int(width), int(height), nullptr, nullptr, window_class.hInstance, nullptr);
   if (!window)
      Fail("CreateWindowEx", GetLastError());
   ShowWindow(window, show);
   return window;
}

inline void PumpMessages()
{
   MSG message = {};
   while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
      DispatchMessageW(&message);
}

// The scripts end an app by closing its stdin
inline void WatchStdin()
{
   std::thread([] {
      while (getchar() != EOF)
         ;
      quit = true;
   }).detach();
}

// `family` must present to it
inline VkSurfaceKHR CreateSurface(HWND window, uint32_t family)
{
   const VkWin32SurfaceCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, .hinstance = GetModuleHandleW(nullptr), .hwnd = window};
   VkSurfaceKHR surface = VK_NULL_HANDLE;
   Check(vkCreateWin32SurfaceKHR(instance, &info, nullptr, &surface), "vkCreateWin32SurfaceKHR");
   VkBool32 presentable = VK_FALSE;
   Check(vkGetPhysicalDeviceSurfaceSupportKHR(physical_device, family, surface, &presentable), "vkGetPhysicalDeviceSurfaceSupportKHR");
   if (!presentable)
      Fail("the queue can't present", family);
   return surface;
}

inline VkSwapchainCreateInfoKHR GetSwapchainInfo(VkSurfaceKHR surface, uint32_t width, uint32_t height, VkFormat format = VK_FORMAT_B8G8R8A8_UNORM)
{
   VkSurfaceCapabilitiesKHR capabilities = {};
   Check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface, &capabilities), "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
   return {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .surface = surface,
      .minImageCount = capabilities.minImageCount + 1,
      .imageFormat = format,
      .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      .imageExtent = {width, height},
      .imageArrayLayers = 1,
      .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = VK_PRESENT_MODE_FIFO_KHR, // With IMMEDIATE, NVIDIA's driver ends the process with an exit code of its own
      .clipped = VK_TRUE};
}

inline VkSwapchainKHR CreateSwapchain(const VkSwapchainCreateInfoKHR& info)
{
   VkSwapchainKHR swapchain = VK_NULL_HANDLE;
   Check(vkCreateSwapchainKHR(device, &info, nullptr, &swapchain), "vkCreateSwapchainKHR");
   return swapchain;
}

inline std::vector<VkImage> GetSwapchainImages(VkSwapchainKHR swapchain)
{
   uint32_t count = 0;
   Check(vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr), "vkGetSwapchainImagesKHR");
   std::vector<VkImage> images(count);
   Check(vkGetSwapchainImagesKHR(device, swapchain, &count, images.data()), "vkGetSwapchainImagesKHR");
   return images;
}

inline void Present(VkQueue queue, VkSwapchainKHR swapchain, uint32_t image, VkSemaphore rendered, const void* chain = nullptr)
{
   const VkPresentInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
      .pNext = chain,
      .waitSemaphoreCount = 1,
      .pWaitSemaphores = &rendered,
      .swapchainCount = 1,
      .pSwapchains = &swapchain,
      .pImageIndices = &image};
   Check(vkQueuePresentKHR(queue, &info), "vkQueuePresentKHR");
}

// ---- The device's objects ----

// From vkCreate`kind`'s structure. It goes with the device.
#define CREATE(kind, info)                                                         \
   [&] {                                                                           \
      Vk##kind created = VK_NULL_HANDLE;                                           \
      Check(vkCreate##kind(device, &(info), nullptr, &created), "vkCreate" #kind); \
      cleanup.push_back([created] { vkDestroy##kind(device, created, nullptr); }); \
      return created;                                                              \
   }()

// The caller's to free
inline VkDeviceMemory Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags, const void* chain = nullptr)
{
   VkPhysicalDeviceMemoryProperties memory = {};
   vkGetPhysicalDeviceMemoryProperties(physical_device, &memory);
   for (uint32_t i = 0; i < memory.memoryTypeCount; i++)
   {
      if ((requirements.memoryTypeBits & (1u << i)) == 0 || (memory.memoryTypes[i].propertyFlags & flags) != flags)
         continue;
      const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = chain, .allocationSize = requirements.size, .memoryTypeIndex = i};
      VkDeviceMemory result = VK_NULL_HANDLE;
      Check(vkAllocateMemory(device, &info, nullptr, &result), "vkAllocateMemory");
      return result;
   }
   Fail("no memory type", flags);
}

inline VkImageCreateInfo GetImageInfo(uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage)
{
   return {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = format,
      .extent = {width, height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = usage};
}

// `chain` is for the allocation
inline void BindOwnMemory(VkImage image, const void* chain = nullptr)
{
   VkMemoryRequirements requirements = {};
   vkGetImageMemoryRequirements(device, image, &requirements);
   const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, chain);
   cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
   Check(vkBindImageMemory(device, image, memory, 0), "vkBindImageMemory");
}

inline VkImage CreateBoundImage(const VkImageCreateInfo& info)
{
   const VkImage image = CREATE(Image, info);
   BindOwnMemory(image);
   return image;
}

inline VkImageView CreateView(VkImage image, VkFormat format, VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT)
{
   const VkImageViewCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = {aspects, 0, VK_REMAINING_MIP_LEVELS, 0, 1}};
   return CREATE(ImageView, info);
}

struct Buffer
{
   VkBuffer buffer = VK_NULL_HANDLE;
   std::byte* data = nullptr; // Of one the CPU sees
   VkDeviceAddress address = 0; // Of one that has it
};

// Which the CPU sees. `cached`: to read a lot of it.
inline Buffer CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool cached = false)
{
   const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
   Buffer buffer = {.buffer = CREATE(Buffer, info)};
   VkMemoryRequirements requirements = {};
   vkGetBufferMemoryRequirements(device, buffer.buffer, &requirements);
   constexpr VkMemoryAllocateFlagsInfo WITH_ADDRESS = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
   const VkDeviceMemory memory = Allocate(requirements,
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | (cached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0),
      usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT ? &WITH_ADDRESS : nullptr);
   cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
   Check(vkBindBufferMemory(device, buffer.buffer, memory, 0), "vkBindBufferMemory");
   void* mapped = nullptr;
   Check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
   buffer.data = static_cast<std::byte*>(mapped);
   return buffer;
}

inline VkSemaphore CreateSemaphoreObject(const void* chain = nullptr)
{
   const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = chain};
   return CREATE(Semaphore, info);
}

inline VkFence CreateFence(VkFenceCreateFlags flags = 0)
{
   const VkFenceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = flags};
   return CREATE(Fence, info);
}

inline VkDescriptorSetLayout CreateSetLayout(std::span<const VkDescriptorSetLayoutBinding> bindings, VkDescriptorSetLayoutCreateFlags flags = 0)
{
   const VkDescriptorSetLayoutCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = flags, .bindingCount = uint32_t(bindings.size()), .pBindings = bindings.data()};
   return CREATE(DescriptorSetLayout, info);
}

inline VkPipelineLayout CreatePipelineLayout(std::span<const VkDescriptorSetLayout> sets, VkPushConstantRange range = {})
{
   const VkPipelineLayoutCreateInfo info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = uint32_t(sets.size()),
      .pSetLayouts = sets.data(),
      .pushConstantRangeCount = range.size ? 1u : 0u,
      .pPushConstantRanges = &range};
   return CREATE(PipelineLayout, info);
}

inline VkDescriptorPool CreateSetPool(uint32_t sets, std::span<const VkDescriptorPoolSize> sizes)
{
   const VkDescriptorPoolCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = sets, .poolSizeCount = uint32_t(sizes.size()), .pPoolSizes = sizes.data()};
   return CREATE(DescriptorPool, info);
}

inline VkDescriptorSet AllocateSet(VkDescriptorPool pool, VkDescriptorSetLayout layout)
{
   const VkDescriptorSetAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &layout};
   VkDescriptorSet set = VK_NULL_HANDLE;
   Check(vkAllocateDescriptorSets(device, &info, &set), "vkAllocateDescriptorSets");
   return set;
}

inline VkFramebuffer CreateFramebuffer(VkRenderPass pass, uint32_t width, uint32_t height, std::span<const VkImageView> views)
{
   const VkFramebufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = pass,
      .attachmentCount = uint32_t(views.size()),
      .pAttachments = views.data(),
      .width = width,
      .height = height,
      .layers = 1};
   return CREATE(Framebuffer, info);
}

// ---- Shaders and pipelines ----

// <name>.spv next to the app
inline std::vector<char> ReadShader(const char* name)
{
   std::ifstream file(std::string(name) + ".spv", std::ios::binary);
   std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   if (code.empty())
      Fail(name, 0);
   return code;
}

// The caller's to destroy
inline VkShaderModule LoadOwnShader(const char* name)
{
   const std::vector<char> code = ReadShader(name);
   const VkShaderModuleCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size(), .pCode = reinterpret_cast<const uint32_t*>(code.data())};
   VkShaderModule module = VK_NULL_HANDLE;
   Check(vkCreateShaderModule(device, &info, nullptr, &module), "vkCreateShaderModule");
   return module;
}

inline VkShaderModule LoadShader(const char* name)
{
   const VkShaderModule module = LoadOwnShader(name);
   cleanup.push_back([module] { vkDestroyShaderModule(device, module, nullptr); });
   return module;
}

// The entry points have their files' names
inline VkPipelineShaderStageCreateInfo GetStage(VkShaderStageFlagBits stage, VkShaderModule module, const char* name)
{
   return {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = stage, .module = module, .pName = name};
}

inline VkPipeline CreateComputePipeline(VkPipelineLayout layout, VkShaderModule module, const char* name, const void* chain = nullptr, VkPipelineCreateFlags flags = 0)
{
   const VkComputePipelineCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .pNext = chain, .flags = flags, .stage = GetStage(VK_SHADER_STAGE_COMPUTE_BIT, module, name), .layout = layout};
   VkPipeline pipeline = VK_NULL_HANDLE;
   Check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), name);
   cleanup.push_back([pipeline] { vkDestroyPipeline(device, pipeline, nullptr); });
   return pipeline;
}

// The state of a graphics pipeline: triangles without vertex buffers, one sample, no depth, one target it replaces, and the viewport and scissor of the
// commands. An app changes what its own has.
struct GraphicsPipelineState
{
   GraphicsPipelineState(VkPipelineLayout layout, VkRenderPass pass, const VkPipelineShaderStageCreateInfo& vertex, const VkPipelineShaderStageCreateInfo& pixel) : stages{vertex, pixel}
   {
      info.layout = layout;
      info.renderPass = pass;
   }

   GraphicsPipelineState(const GraphicsPipelineState&) = delete;
   GraphicsPipelineState& operator=(const GraphicsPipelineState&) = delete;

   VkPipeline Create() const
   {
      VkPipeline pipeline = VK_NULL_HANDLE;
      Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), stages[1].pName);
      cleanup.push_back([pipeline] { vkDestroyPipeline(device, pipeline, nullptr); });
      return pipeline;
   }

   VkPipelineShaderStageCreateInfo stages[2];
   VkPipelineVertexInputStateCreateInfo vertex_input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkPipelineViewportStateCreateInfo viewports = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
   VkPipelineRasterizationStateCreateInfo rasterization = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.f};
   VkPipelineMultisampleStateCreateInfo multisample = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   VkPipelineDepthStencilStateCreateInfo depth_stencil = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
   VkPipelineColorBlendAttachmentState targets[2] = {{.colorWriteMask = 0xF}, {.colorWriteMask = 0xF}};
   VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = targets};
   static constexpr VkDynamicState VIEWPORT_AND_SCISSOR[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo dynamic = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = VIEWPORT_AND_SCISSOR};
   VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2,
      .pStages = stages,
      .pVertexInputState = &vertex_input,
      .pInputAssemblyState = &assembly,
      .pViewportState = &viewports,
      .pRasterizationState = &rasterization,
      .pMultisampleState = &multisample,
      .pDepthStencilState = &depth_stencil,
      .pColorBlendState = &blend,
      .pDynamicState = &dynamic};
};

// ---- Commands ----

inline VkCommandPool CreateCommandPool(uint32_t family)
{
   const VkCommandPoolCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
   return CREATE(CommandPool, info);
}

inline VkCommandBuffer AllocateCommands(VkCommandPool pool, VkCommandBufferLevel level = VK_COMMAND_BUFFER_LEVEL_PRIMARY)
{
   const VkCommandBufferAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = level, .commandBufferCount = 1};
   VkCommandBuffer commands = VK_NULL_HANDLE;
   Check(vkAllocateCommandBuffers(device, &info, &commands), "vkAllocateCommandBuffers");
   return commands;
}

// `in_pass`: a secondary one that continues the pass of its inheritance
inline void Begin(VkCommandBuffer commands, const VkCommandBufferInheritanceInfo* inheritance = nullptr, bool in_pass = true)
{
   const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | (inheritance && in_pass ? VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT : 0u),
      .pInheritanceInfo = inheritance};
   Check(vkBeginCommandBuffer(commands, &info), "vkBeginCommandBuffer");
}

inline void End(VkCommandBuffer commands)
{
   Check(vkEndCommandBuffer(commands), "vkEndCommandBuffer");
}

// After everything and before everything
inline void Transition(VkCommandBuffer commands, VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT)
{
   const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = {aspects, 0, VK_REMAINING_MIP_LEVELS, 0, 1}};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

// From the copies' layout, for the CPU
inline void CopyToBuffer(VkCommandBuffer commands, VkImage image, uint32_t width, uint32_t height, const Buffer& buffer, VkDeviceSize offset = 0)
{
   const VkBufferImageCopy copy = {.bufferOffset = offset, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {width, height, 1}};
   vkCmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer.buffer, 1, &copy);
   const VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
}

constexpr VkImageSubresourceRange COLOR_RANGE = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

// All that an app draws to a swapchain's image
inline void ClearForPresent(VkCommandBuffer commands, VkImage image, const VkClearColorValue& color = {})
{
   Transition(commands, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   vkCmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &COLOR_RANGE);
   Transition(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
}

// Between an image's acquire and its present, neither with null semaphores
inline void Submit(VkQueue queue, VkCommandBuffer commands, VkSemaphore acquired, VkSemaphore rendered, VkFence fence)
{
   constexpr VkPipelineStageFlags WAIT = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .waitSemaphoreCount = acquired ? 1u : 0u,
      .pWaitSemaphores = &acquired,
      .pWaitDstStageMask = &WAIT,
      .commandBufferCount = 1,
      .pCommandBuffers = &commands,
      .signalSemaphoreCount = rendered ? 1u : 0u,
      .pSignalSemaphores = &rendered};
   Check(vkQueueSubmit(queue, 1, &info, fence), "vkQueueSubmit");
}

inline void Wait(VkFence fence)
{
   Check(vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000'000), "vkWaitForFences");
}

inline void WaitAndReset(VkFence fence)
{
   Wait(fence);
   Check(vkResetFences(device, 1, &fence), "vkResetFences");
}

// A window's swapchain, in the first format of its surface
struct WindowSwapchain
{
   // The window's size too, in place of the last one
   void Create(uint32_t width, uint32_t height, const void* chain = nullptr)
   {
      SetWindowPos(window, nullptr, 0, 0, int(width), int(height), SWP_NOZORDER | SWP_NOACTIVATE);
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      uint32_t count = 1;
      VkSurfaceFormatKHR format = {};
      vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &count, &format);
      VkSwapchainCreateInfoKHR info = GetSwapchainInfo(surface, width, height, format.format);
      info.pNext = chain;
      info.imageColorSpace = format.colorSpace;
      info.oldSwapchain = handle;
      const VkSwapchainKHR old = std::exchange(handle, CreateSwapchain(info));
      vkDestroySwapchainKHR(device, old, nullptr);
      images = GetSwapchainImages(handle);
      while (rendered.size() < images.size())
         rendered.push_back(CreateSemaphoreObject());
   }

   uint32_t Acquire(VkSemaphore acquired) const
   {
      uint32_t image = 0;
      Check(vkAcquireNextImageKHR(device, handle, UINT64_MAX, acquired, VK_NULL_HANDLE, &image), "vkAcquireNextImageKHR");
      return image;
   }

   HWND window = nullptr;
   VkSurfaceKHR surface = VK_NULL_HANDLE;
   VkSwapchainKHR handle = VK_NULL_HANDLE;
   std::vector<VkImage> images;
   std::vector<VkSemaphore> rendered; // One per image: a present may still wait for the last one's
};

// ---- The end ----

// With what the helpers made: what the validation layer finds left then is Luma's
inline void DestroyDevice(VkSwapchainKHR swapchain = VK_NULL_HANDLE)
{
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
   vkDestroySwapchainKHR(device, swapchain, nullptr);
   while (!cleanup.empty())
   {
      cleanup.back()();
      cleanup.pop_back();
   }
   vkDestroyDevice(device, nullptr);
}

[[noreturn]] inline void EndApp()
{
   Report(validation_errors == 0, "validation", std::to_string(validation_errors) + " errors");
   printf("%d failures\n", failures);
   fflush(stdout);
   ExitProcess(failures ? 1 : 0);
}
