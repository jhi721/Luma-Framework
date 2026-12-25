// A small ReShade, to load as ReShade64.dll: the layer and the add-on API as far as Luma uses them, with one effect, which makes the left half of a
// presented image white. Like the real one it loads the add-ons with an instance, runs their events, and adds to a swapchain's usage what its effect needs.
#include <algorithm>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include <Windows.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include "../VulkanCaptureTest/VulkanLayer.hpp"
#include "Compatibility/ReShade/ReShadeABI.hpp"
#include "ReShadeLayer.hpp"

namespace {
namespace ABI = Luma::Compatibility::ReShade::ABI;
using ABI::Event;

struct Swapchain
{
   VkDevice device = VK_NULL_HANDLE;
   VkExtent2D extent = {};
   std::vector<VkImage> images;
   std::vector<VkSemaphore> drawn; // One per image
   std::vector<VkCommandBuffer> commands;
   std::vector<VkFence> done;
};

struct Registered
{
   void* module = nullptr;
   Event event = {};
   void* callback = nullptr;
};

std::recursive_mutex mutex; // Of all of it, held in a present as the real one's is: an add-on or a layer below can submit
std::map<VkSwapchainKHR, Swapchain> swapchains;

struct Queue
{
   VkDevice device = VK_NULL_HANDLE;
   uint32_t family = 0;
};

// What the effect draws with
struct Effect
{
   std::map<uint32_t, VkCommandPool> pools; // By queue family
   VkBuffer buffer = VK_NULL_HANDLE; // The seen texel, then white ones
   VkDeviceMemory memory = VK_NULL_HANDLE;
   uint32_t* texels = nullptr;
};

std::map<VkQueue, Queue> queues;
std::map<VkDevice, Effect> effects;
VkDevice last_drawn = VK_NULL_HANDLE; // Whose effect saw the texel that GetSeen tells
std::vector<void*> addons;
std::vector<Registered> events;
ReShadeSeen seen;
constexpr VkDeviceSize WHITE = 256, SIZE = WHITE + VkDeviceSize(1024) * 1024 * 4;

// ---- The add-on API ----

struct FakeDevice final : ABI::Device
{
   explicit FakeDevice(VkDevice native) : native(native) {}

   uint64_t GetNative() const override { return uint64_t(uintptr_t(native)); }

   void GetPrivateData(const uint8_t*, uint64_t*) const override {}

   void SetPrivateData(const uint8_t*, const uint64_t) override {}

   ABI::DeviceApi GetApi() const override { return ABI::DeviceApi::Vulkan; }

   VkDevice native = VK_NULL_HANDLE;
};

struct FakeObject final : ABI::DeviceObject
{
   FakeObject(uint64_t native, VkDevice device) : native(native), device(device) {}

   uint64_t GetNative() const override { return native; }

   void GetPrivateData(const uint8_t*, uint64_t*) const override {}

   void SetPrivateData(const uint8_t*, const uint64_t) override {}

   ABI::Device* GetDevice() override { return &device; }

   uint64_t native = 0;
   FakeDevice device;
};

// Whether a handler returned true
template <typename Result = void, typename... Arguments>
bool Invoke(Event event, Arguments... arguments)
{
   bool stopped = false;
   for (const Registered& entry : std::vector(events))
   {
      if (entry.event != event)
         continue;
      const auto callback = reinterpret_cast<Result(__cdecl*)(Arguments...)>(entry.callback);
      if constexpr (std::is_same_v<Result, bool>)
         stopped |= callback(arguments...);
      else
         callback(arguments...);
   }
   return stopped;
}

void* FindModule(const void* address)
{
   HMODULE module = nullptr;
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module);
   return module;
}

// ---- The effect ----

void Barrier(VkCommandBuffer commands, VkImage image, VkImageLayout from, VkImageLayout to)
{
   const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   NEXT(commands, vkCmdPipelineBarrier)(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

void CreateBuffer(const Device& device, Effect& effect)
{
   const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = SIZE, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   NEXT(device.handle, vkCreateBuffer)(device.handle, &info, nullptr, &effect.buffer);
   VkMemoryRequirements requirements = {};
   NEXT(device.handle, vkGetBufferMemoryRequirements)(device.handle, effect.buffer, &requirements);
   VkPhysicalDeviceMemoryProperties properties = {};
   NEXT(device.physical_device, vkGetPhysicalDeviceMemoryProperties)(device.physical_device, &properties);
   constexpr VkMemoryPropertyFlags WANTED = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   uint32_t type = 0;
   while (!(requirements.memoryTypeBits >> type & 1) || (properties.memoryTypes[type].propertyFlags & WANTED) != WANTED)
      type++;
   const VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = type};
   NEXT(device.handle, vkAllocateMemory)(device.handle, &allocate, nullptr, &effect.memory);
   NEXT(device.handle, vkBindBufferMemory)(device.handle, effect.buffer, effect.memory, 0);
   void* mapped = nullptr;
   NEXT(device.handle, vkMapMemory)(device.handle, effect.memory, 0, VK_WHOLE_SIZE, 0, &mapped);
   effect.texels = static_cast<uint32_t*>(mapped);
   std::fill_n(effect.texels, SIZE / 4, UINT32_MAX);
}

VkCommandBuffer AllocateCommands(const Device& device, Effect& effect, uint32_t family)
{
   VkCommandPool& pool = effect.pools[family];
   if (!pool)
   {
      const VkCommandPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
      NEXT(device.handle, vkCreateCommandPool)(device.handle, &info, nullptr, &pool);
   }
   const VkCommandBufferAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer commands = VK_NULL_HANDLE;
   NEXT(device.handle, vkAllocateCommandBuffers)(device.handle, &info, &commands);
   device.set_loader_data(device.handle, commands);
   return commands;
}

// Returns what the present waits for then
VkSemaphore Draw(VkQueue queue, Swapchain& swapchain, uint32_t index, const VkPresentInfoKHR& present)
{
   const Device device = FindDevice(queue);
   Effect& effect = effects[device.handle];
   last_drawn = device.handle;
   if (!effect.buffer)
      CreateBuffer(device, effect);
   VkCommandBuffer& commands = swapchain.commands[index];
   if (!commands)
      commands = AllocateCommands(device, effect, queues.at(queue).family);
   NEXT(device.handle, vkWaitForFences)(device.handle, 1, &swapchain.done[index], VK_TRUE, 5'000'000'000);
   NEXT(device.handle, vkResetFences)(device.handle, 1, &swapchain.done[index]);
   const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   NEXT(commands, vkBeginCommandBuffer)(commands, &begin);
   const VkImage image = swapchain.images[index];
   const VkExtent2D half = {swapchain.extent.width / 2, swapchain.extent.height};
   Barrier(commands, image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   const VkBufferImageCopy texel = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageOffset = {int32_t(half.width / 2), int32_t(half.height / 2), 0}, .imageExtent = {1, 1, 1}};
   NEXT(commands, vkCmdCopyImageToBuffer)(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, effect.buffer, 1, &texel);
   Barrier(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   const VkBufferImageCopy white = {.bufferOffset = WHITE, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {half.width, half.height, 1}};
   NEXT(commands, vkCmdCopyBufferToImage)(commands, effect.buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &white);
   Barrier(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
   NEXT(commands, vkEndCommandBuffer)(commands);
   const std::vector<VkPipelineStageFlags> stages(present.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .waitSemaphoreCount = present.waitSemaphoreCount,
      .pWaitSemaphores = present.pWaitSemaphores,
      .pWaitDstStageMask = stages.data(),
      .commandBufferCount = 1,
      .pCommandBuffers = &commands,
      .signalSemaphoreCount = 1,
      .pSignalSemaphores = &swapchain.drawn[index]};
   NEXT(queue, vkQueueSubmit)(queue, 1, &submit, swapchain.done[index]);
   return swapchain.drawn[index];
}

// ---- The layer ----

void Release(Swapchain& swapchain)
{
   NEXT(swapchain.device, vkDeviceWaitIdle)(swapchain.device);
   for (const VkSemaphore semaphore : swapchain.drawn)
      NEXT(swapchain.device, vkDestroySemaphore)(swapchain.device, semaphore, nullptr);
   for (const VkFence fence : swapchain.done)
      NEXT(swapchain.device, vkDestroyFence)(swapchain.device, fence, nullptr);
}

void VKAPI_CALL GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue)
{
   NEXT(device, vkGetDeviceQueue)(device, family, index, queue);
   std::scoped_lock lock(mutex);
   queues[*queue] = {device, family};
}

VkResult VKAPI_CALL CreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* allocator, VkSwapchainKHR* handle)
{
   VkSwapchainCreateInfoKHR used = *info;
   used.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   VkResult result = VK_SUCCESS;
   {
      const DriversCall call;
      result = NEXT(device, vkCreateSwapchainKHR)(device, &used, allocator, handle);
   }
   if (result != VK_SUCCESS)
      return result;
   Swapchain swapchain = {.device = device, .extent = info->imageExtent};
   uint32_t count = 0;
   NEXT(device, vkGetSwapchainImagesKHR)(device, *handle, &count, nullptr);
   swapchain.images.resize(count);
   NEXT(device, vkGetSwapchainImagesKHR)(device, *handle, &count, swapchain.images.data());
   swapchain.commands.resize(count);
   constexpr VkSemaphoreCreateInfo SEMAPHORE = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   constexpr VkFenceCreateInfo FENCE = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
   for (uint32_t i = 0; i < count; i++)
   {
      NEXT(device, vkCreateSemaphore)(device, &SEMAPHORE, nullptr, &swapchain.drawn.emplace_back());
      NEXT(device, vkCreateFence)(device, &FENCE, nullptr, &swapchain.done.emplace_back());
   }
   std::scoped_lock lock(mutex);
   seen.format = info->imageFormat;
   seen.color_space = info->imageColorSpace;
   swapchains[*handle] = std::move(swapchain);
   Invoke(Event::InitEffectRuntime, static_cast<void*>(&seen));
   return result;
}

void VKAPI_CALL DestroySwapchain(VkDevice device, VkSwapchainKHR handle, const VkAllocationCallbacks* allocator)
{
   {
      std::scoped_lock lock(mutex);
      if (const auto found = swapchains.find(handle); found != swapchains.end())
      {
         Invoke(Event::DestroyEffectRuntime, static_cast<void*>(&seen));
         Release(found->second);
         swapchains.erase(found);
      }
   }
   const DriversCall call;
   NEXT(device, vkDestroySwapchainKHR)(device, handle, allocator);
}

VkResult VKAPI_CALL QueuePresent(VkQueue queue, const VkPresentInfoKHR* present)
{
   const VkDevice device = FindDevice(queue).handle;
   std::scoped_lock lock(mutex);
   VkPresentInfoKHR used = *present;
   FakeObject commands(uint64_t(uintptr_t(queue)), device);
   VkSemaphore drawn = VK_NULL_HANDLE;
   for (uint32_t i = 0; i < present->swapchainCount; i++)
   {
      const auto swapchain = swapchains.find(present->pSwapchains[i]);
      if (swapchain == swapchains.end() || swapchain->second.extent.width < 160) // The real one has no effects on tiny ones either
         continue;
      FakeObject object((uint64_t)present->pSwapchains[i], device);
      const void* const none = nullptr;
      Invoke(Event::Present, static_cast<void*>(&commands), static_cast<ABI::DeviceObject*>(&object), none, none, 0u, none);
      Invoke(Event::ReShadeBeginEffects, static_cast<void*>(&seen), static_cast<void*>(&commands), ABI::Handle(), ABI::Handle());
      drawn = Draw(queue, swapchain->second, present->pImageIndices[i], used);
      Invoke(Event::ReShadeFinishEffects, static_cast<void*>(&seen), static_cast<void*>(&commands), ABI::Handle(), ABI::Handle());
      used.waitSemaphoreCount = 1;
      used.pWaitSemaphores = &drawn;
   }
   VkResult result = VK_SUCCESS;
   {
      const DriversCall call;
      result = NEXT(queue, vkQueuePresentKHR)(queue, &used);
   }
   for (uint32_t i = 0; i < present->swapchainCount; i++)
   {
      FakeObject object((uint64_t)present->pSwapchains[i], device);
      Invoke(Event::FinishPresent, static_cast<void*>(&commands), static_cast<ABI::DeviceObject*>(&object));
   }
   return result;
}

void VKAPI_CALL Dispatch(VkCommandBuffer commands, uint32_t x, uint32_t y, uint32_t z)
{
   FakeObject object(uint64_t(uintptr_t(commands)), FindDevice(commands).handle);
   if (!Invoke<bool>(Event::Dispatch, static_cast<ABI::DeviceObject*>(&object), x, y, z))
      NEXT(commands, vkCmdDispatch)(commands, x, y, z);
}

} // namespace

void OnDestroyDevice(const Device& destroyed)
{
   const VkDevice device = destroyed.handle;
   std::scoped_lock lock(mutex);
   std::erase_if(swapchains, [&](const auto& entry) { return entry.second.device == device; });
   std::erase_if(queues, [&](const auto& entry) { return entry.second.device == device; });
   const auto effect = effects.find(device);
   if (effect == effects.end())
      return;
   for (const auto& [family, pool] : effect->second.pools)
      NEXT(device, vkDestroyCommandPool)(device, pool, nullptr);
   NEXT(device, vkDestroyBuffer)(device, effect->second.buffer, nullptr);
   NEXT(device, vkFreeMemory)(device, effect->second.memory, nullptr);
   effects.erase(effect);
}

EXPORT VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* allocator, VkInstance* instance)
{
   {
      std::scoped_lock lock(mutex);
      seen.instances++;
      seen.addon_loads++;
      seen.early_addons += !addons.empty();
   }
   return CreateInstance(info, allocator, instance);
}

EXPORT VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator, VkDevice* device)
{
   return CreateDevice(physical_device, info, allocator, device);
}

PFN_vkVoidFunction FindOwn(const char* name)
{
#define OWN(function, own)           \
   if (strcmp(name, #function) == 0) \
      return reinterpret_cast<PFN_vkVoidFunction>(&own);
   OWN(vkGetDeviceQueue, GetDeviceQueue)
   OWN(vkCreateSwapchainKHR, CreateSwapchain)
   OWN(vkDestroySwapchainKHR, DestroySwapchain)
   OWN(vkQueuePresentKHR, QueuePresent)
   OWN(vkCmdDispatch, Dispatch)
#undef OWN
   return nullptr;
}

namespace {
// Its exports are what the loader calls, as the real one's
PFN_vkVoidFunction VKAPI_CALL GetInstanceProc(VkInstance instance, const char* name)
{
   if (strcmp(name, "vkCreateInstance") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateInstance);
   if (strcmp(name, "vkCreateDevice") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDevice);
   return vkGetInstanceProcAddr(instance, name);
}
} // namespace

// Declared without the export in Vulkan's header
#pragma comment(linker, "/EXPORT:vkNegotiateLoaderLayerInterfaceVersion")

extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* version)
{
   version->loaderLayerInterfaceVersion = 2;
   version->pfnGetInstanceProcAddr = &GetInstanceProc;
   version->pfnGetDeviceProcAddr = &vkGetDeviceProcAddr;
   version->pfnGetPhysicalDeviceProcAddr = nullptr;
   return VK_SUCCESS;
}

EXPORT const char* const ReShadeVersion = "6.8.0";

EXPORT bool ReShadeRegisterAddon(void* module, uint32_t api_version)
{
   std::scoped_lock lock(mutex);
   if (api_version > ABI::API_VERSION || std::ranges::contains(addons, module))
      return false;
   addons.push_back(module);
   return true;
}

EXPORT void ReShadeRegisterEventForAddon(void* module, Event event, void* callback)
{
   std::scoped_lock lock(mutex);
   if (std::ranges::contains(addons, module))
      events.push_back({module, event, callback});
}

EXPORT void ReShadeRegisterEvent(Event event, void* callback)
{
   ReShadeRegisterEventForAddon(FindModule(callback), event, callback);
}

EXPORT void ReShadeUnregisterEventForAddon(void* module, Event event, void* callback)
{
   std::scoped_lock lock(mutex);
   std::erase_if(events, [&](const Registered& entry) { return entry.module == module && entry.event == event && entry.callback == callback; });
}

EXPORT void ReShadeUnregisterEvent(Event event, void* callback)
{
   ReShadeUnregisterEventForAddon(FindModule(callback), event, callback);
}

EXPORT void ReShadeUnregisterAddon(void* module)
{
   std::scoped_lock lock(mutex);
   std::erase_if(events, [&](const Registered& entry) { return entry.module == module; });
   std::erase(addons, module);
}

EXPORT void GetSeen(ReShadeSeen* current)
{
   std::scoped_lock lock(mutex);
   *current = seen;
   const auto effect = effects.find(last_drawn);
   current->texel = effect != effects.end() && effect->second.texels ? effect->second.texels[0] : 0;
}

EXPORT bool OpenOverlay(bool open)
{
   std::scoped_lock lock(mutex);
   return !Invoke<bool>(Event::ReShadeOpenOverlay, static_cast<void*>(&seen), open, 0);
}

// As the real one's: not twice in a process, and only where it was asked for
BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID)
{
   return reason != DLL_PROCESS_ATTACH || GetEnvironmentVariableW(L"RESHADE_DISABLE_LOADING_CHECK", nullptr, 0) != 0 || GetFileAttributesW(L"ReShade.ini") != INVALID_FILE_ATTRIBUTES;
}
