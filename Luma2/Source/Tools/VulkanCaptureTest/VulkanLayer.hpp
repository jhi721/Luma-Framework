#pragma once

// What the tests' Vulkan layers share: the way to the next layer or the driver. Included by a layer's only source file, which defines FindOwn and
// OnDestroyDevice. There can be several instances and devices at once: an SDK makes an instance of its own next to the app's, as Streamline does to
// look for the GPU, and a driver a device, as AMD's to present through DXGI when the app's d3d11.dll is DXVK's. What the layers count, keep and refuse
// is for the app's devices, with Luma's and the SDKs' work on them. One made inside a call of the driver is the driver's own: the layer passes its
// calls on.

#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <shared_mutex>

#include <Windows.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#define EXPORT extern "C" __declspec(dllexport)
#ifndef _WIN64 // The loader asks for the plain names
#pragma comment(linker, "/export:vkGetDeviceProcAddr=_vkGetDeviceProcAddr@8")
#pragma comment(linker, "/export:vkGetInstanceProcAddr=_vkGetInstanceProcAddr@8")
#endif

struct Instance
{
   VkInstance handle = VK_NULL_HANDLE;
   PFN_vkGetInstanceProcAddr next_proc = nullptr;
};

struct Device
{
   VkDevice handle = VK_NULL_HANDLE;
   VkInstance instance = VK_NULL_HANDLE;
   VkPhysicalDevice physical_device = VK_NULL_HANDLE;
   PFN_vkGetDeviceProcAddr next_proc = nullptr;
   PFN_vkSetDeviceLoaderData set_loader_data = nullptr; // For the command buffers a layer allocates
   bool is_drivers = false;
   uint64_t number = 0; // In the order they were made
};

inline std::shared_mutex handles_mutex; // Of these
inline std::map<void*, Instance> instances; // By the loader's table, which an instance's physical devices have too
inline std::map<void*, Device> devices; // The same, with a device's queues and command buffers
inline uint64_t device_count = 0;

inline void* GetTable(const void* handle)
{
   return handle ? *static_cast<void* const*>(handle) : nullptr;
}

// Of an instance or a physical device
inline Instance FindInstance(const void* handle)
{
   std::shared_lock lock(handles_mutex);
   const auto found = instances.find(GetTable(handle));
   return found != instances.end() ? found->second : Instance();
}

// Of a device, a queue or a command buffer
inline Device FindDevice(const void* handle)
{
   std::shared_lock lock(handles_mutex);
   const auto found = devices.find(GetTable(handle));
   return found != devices.end() ? found->second : Device();
}

// The last one of the app's that isn't destroyed
inline Device GetLastDevice()
{
   std::shared_lock lock(handles_mutex);
   Device last;
   for (const auto& [table, device] : devices)
   {
      if (!device.is_drivers && device.number > last.number)
         last = device;
   }
   return last;
}

inline PFN_vkVoidFunction FindNext(const Instance& instance, const char* name)
{
   return instance.next_proc ? instance.next_proc(instance.handle, name) : nullptr;
}

inline PFN_vkVoidFunction FindNext(const Device& device, const char* name)
{
   return device.next_proc ? device.next_proc(device.handle, name) : nullptr;
}

inline Instance FindOwner(VkInstance handle) { return FindInstance(handle); }

inline Instance FindOwner(VkPhysicalDevice handle) { return FindInstance(handle); }

inline Device FindOwner(VkDevice handle) { return FindDevice(handle); }

inline Device FindOwner(VkQueue handle) { return FindDevice(handle); }

inline Device FindOwner(VkCommandBuffer handle) { return FindDevice(handle); }

// The next one's, for the handle that the call is about
#define NEXT(handle, name) reinterpret_cast<PFN_##name>(FindNext(FindOwner(handle), #name))

// While it lives, this thread is in a call of the driver's that can make a device: the ones that make, destroy and present a swapchain
struct DriversCall
{
   DriversCall() { depth++; }

   ~DriversCall() { depth--; }

   DriversCall(const DriversCall&) = delete;
   DriversCall& operator=(const DriversCall&) = delete;

   static inline thread_local int depth = 0;
};

// Who makes a device in the driver's call
inline void PrintCallers()
{
   void* addresses[62] = {};
   const USHORT count = CaptureStackBackTrace(1, 62, addresses, nullptr);
   printf("  a device is made inside the driver's call, by:");
   HMODULE last = nullptr;
   for (USHORT i = 0; i < count; i++)
   {
      HMODULE module = nullptr;
      char path[MAX_PATH] = "?";
      GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<const char*>(addresses[i]), &module);
      if (module == last)
         continue;
      GetModuleFileNameA(module, path, MAX_PATH);
      printf(" < %s+0x%zX", path, size_t(static_cast<const char*>(addresses[i]) - reinterpret_cast<const char*>(module)));
      last = module;
   }
   printf("\n");
   fflush(stdout);
}

// The layer's own function of this name, or null
PFN_vkVoidFunction FindOwn(const char* name);
// Before a device of the app's is destroyed: nothing of it may stay
void OnDestroyDevice(const Device& device);

template <typename Link, typename Info>
Link* FindLink(const Info& info, VkStructureType type, VkLayerFunction function = VK_LAYER_LINK_INFO)
{
   for (auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
   {
      auto* link = reinterpret_cast<Link*>(const_cast<VkBaseInStructure*>(chain));
      if (chain->sType == type && link->function == function)
         return link;
   }
   return nullptr;
}

inline VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* allocator, VkInstance* instance)
{
   auto* link = FindLink<VkLayerInstanceCreateInfo>(*info, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO);
   const PFN_vkGetInstanceProcAddr next_proc = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
   link->u.pLayerInfo = link->u.pLayerInfo->pNext;
   const VkResult result = reinterpret_cast<PFN_vkCreateInstance>(next_proc(nullptr, "vkCreateInstance"))(info, allocator, instance);
   std::scoped_lock lock(handles_mutex);
   if (result == VK_SUCCESS)
      instances[GetTable(*instance)] = {*instance, next_proc};
   return result;
}

inline void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks* allocator)
{
   if (!instance)
      return;
   const auto next = NEXT(instance, vkDestroyInstance);
   {
      std::scoped_lock lock(handles_mutex); // Before: another one can get its table
      instances.erase(GetTable(instance));
   }
   next(instance, allocator);
}

inline VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator, VkDevice* device)
{
   auto* link = FindLink<VkLayerDeviceCreateInfo>(*info, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);
   Device created = {.instance = FindInstance(physical_device).handle,
      .physical_device = physical_device,
      .next_proc = link->u.pLayerInfo->pfnNextGetDeviceProcAddr,
      .set_loader_data = FindLink<VkLayerDeviceCreateInfo>(*info, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LOADER_DATA_CALLBACK)->u.pfnSetDeviceLoaderData,
      .is_drivers = DriversCall::depth > 0};
   link->u.pLayerInfo = link->u.pLayerInfo->pNext;
   const VkResult result = NEXT(physical_device, vkCreateDevice)(physical_device, info, allocator, device);
   if (result != VK_SUCCESS)
      return result;
   if (created.is_drivers)
      PrintCallers();
   created.handle = *device;
   std::scoped_lock lock(handles_mutex);
   created.number = ++device_count;
   devices[GetTable(*device)] = created;
   return result;
}

inline void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* allocator)
{
   const Device destroyed = FindDevice(device);
   if (!destroyed.handle)
      return;
   if (!destroyed.is_drivers)
      OnDestroyDevice(destroyed);
   const auto next = NEXT(device, vkDestroyDevice);
   {
      std::scoped_lock lock(handles_mutex); // Before: another one can get its table
      devices.erase(GetTable(device));
   }
   next(device, allocator);
}

EXPORT inline PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* name)
{
   if (strcmp(name, "vkGetDeviceProcAddr") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceProcAddr);
   if (strcmp(name, "vkDestroyDevice") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&DestroyDevice);
   const Device found = FindDevice(device);
   const PFN_vkVoidFunction next = FindNext(found, name);
   const PFN_vkVoidFunction own = next && !found.is_drivers ? FindOwn(name) : nullptr;
   return own ? own : next;
}

EXPORT inline PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* name)
{
   if (strcmp(name, "vkGetInstanceProcAddr") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&vkGetInstanceProcAddr);
   if (strcmp(name, "vkGetDeviceProcAddr") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceProcAddr);
   if (strcmp(name, "vkCreateInstance") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&CreateInstance);
   if (strcmp(name, "vkDestroyInstance") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&DestroyInstance);
   if (strcmp(name, "vkCreateDevice") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&CreateDevice);
   if (strcmp(name, "vkDestroyDevice") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&DestroyDevice);
   if (const PFN_vkVoidFunction own = FindOwn(name))
      return own;
   return FindNext(FindInstance(instance), name);
}
