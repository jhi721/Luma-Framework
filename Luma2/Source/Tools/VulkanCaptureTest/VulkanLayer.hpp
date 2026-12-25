#pragma once

// What the tests' Vulkan layers share: the way to the next layer or the driver, for one instance and one device at a time. Included by a layer's only
// source file, which defines FindOwn.

#include <cstring>

#define VK_NO_PROTOTYPES
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#define EXPORT extern "C" __declspec(dllexport)
#ifndef _WIN64 // The loader asks for the plain names
#pragma comment(linker, "/export:vkGetDeviceProcAddr=_vkGetDeviceProcAddr@8")
#pragma comment(linker, "/export:vkGetInstanceProcAddr=_vkGetInstanceProcAddr@8")
#endif

inline PFN_vkGetInstanceProcAddr next_instance_proc = nullptr;
inline PFN_vkGetDeviceProcAddr next_device_proc = nullptr;
inline PFN_vkSetDeviceLoaderData set_loader_data = nullptr; // For the command buffers a layer allocates
inline VkInstance created_instance = VK_NULL_HANDLE;
inline VkPhysicalDevice created_physical_device = VK_NULL_HANDLE;
inline VkDevice created_device = VK_NULL_HANDLE;

// The next one's
#define NEXT(name) reinterpret_cast<PFN_##name>(next_device_proc(created_device, #name))

// The layer's own function of this name, or null
PFN_vkVoidFunction FindOwn(const char* name);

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
   next_instance_proc = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
   link->u.pLayerInfo = link->u.pLayerInfo->pNext;
   const VkResult result = reinterpret_cast<PFN_vkCreateInstance>(next_instance_proc(nullptr, "vkCreateInstance"))(info, allocator, instance);
   created_instance = result == VK_SUCCESS ? *instance : VK_NULL_HANDLE;
   return result;
}

inline VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator, VkDevice* device)
{
   auto* link = FindLink<VkLayerDeviceCreateInfo>(*info, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);
   next_device_proc = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
   set_loader_data = FindLink<VkLayerDeviceCreateInfo>(*info, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LOADER_DATA_CALLBACK)->u.pfnSetDeviceLoaderData;
   link->u.pLayerInfo = link->u.pLayerInfo->pNext;
   const VkResult result = reinterpret_cast<PFN_vkCreateDevice>(next_instance_proc(created_instance, "vkCreateDevice"))(physical_device, info, allocator, device);
   created_device = result == VK_SUCCESS ? *device : VK_NULL_HANDLE;
   created_physical_device = physical_device;
   return result;
}

EXPORT inline PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* name)
{
   if (strcmp(name, "vkGetDeviceProcAddr") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&vkGetDeviceProcAddr);
   const PFN_vkVoidFunction next = next_device_proc(device, name);
   const PFN_vkVoidFunction own = next ? FindOwn(name) : nullptr;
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
   if (strcmp(name, "vkCreateDevice") == 0)
      return reinterpret_cast<PFN_vkVoidFunction>(&CreateDevice);
   if (const PFN_vkVoidFunction own = FindOwn(name))
      return own;
   return next_instance_proc ? next_instance_proc(instance, name) : nullptr;
}
