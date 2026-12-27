// The system's vulkan-1.dll: each function tells its name, some also the arguments they got

#include <Windows.h>

#include <intrin.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "FakeVulkan.hpp"

#ifdef _WIN64
#define EXPORT_DECORATED(name, arguments_size) __pragma(comment(linker, "/EXPORT:" #name))
#else
#define EXPORT_DECORATED(name, arguments_size) __pragma(comment(linker, "/EXPORT:" #name "=_" #name "@" #arguments_size))
#endif
EXPORT_DECORATED(vkCmdPipelineBarrier, 40)
EXPORT_DECORATED(vkCmdSetDepthBias, 16)
EXPORT_DECORATED(vkCmdSetLineWidth, 8)
EXPORT_DECORATED(vkGetBufferDeviceAddress, 8)
EXPORT_DECORATED(vkCreateDevice, 16)
EXPORT_DECORATED(vkCreateInstance, 12)
EXPORT_DECORATED(vkGetDeviceProcAddr, 8)
EXPORT_DECORATED(vkGetInstanceProcAddr, 8)

namespace {
volatile bool is_ready = false;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, void*)
{
   if (reason == DLL_PROCESS_ATTACH)
   {
      Sleep(200); // Other threads must not come in meanwhile
      is_ready = true;
   }
   return TRUE;
}

extern "C"
{
#define X(name)                                                \
   __declspec(dllexport) const char* name(const void** caller) \
   {                                                           \
      *caller = _ReturnAddress();                              \
      return is_ready ? #name : "a dll that isn't ready";      \
   }
#include "Names.hpp"
#undef X

   void VKAPI_CALL vkCmdPipelineBarrier(VkCommandBuffer command_buffer, VkPipelineStageFlags source, VkPipelineStageFlags destination, VkDependencyFlags flags, uint32_t memory_count,
      const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images)
   {
      *reinterpret_cast<Received*>(command_buffer) = {.name = "vkCmdPipelineBarrier",
         .caller = _ReturnAddress(),
         .integers = {source, destination, flags, memory_count, uintptr_t(memory), buffer_count, uintptr_t(buffers), image_count, uintptr_t(images)}};
   }

   void VKAPI_CALL vkCmdSetDepthBias(VkCommandBuffer command_buffer, float constant, float clamp, float slope)
   {
      *reinterpret_cast<Received*>(command_buffer) = {.name = "vkCmdSetDepthBias", .caller = _ReturnAddress(), .floats = {constant, clamp, slope}};
   }

   void VKAPI_CALL vkCmdSetLineWidth(VkCommandBuffer command_buffer, float width)
   {
      *reinterpret_cast<Received*>(command_buffer) = {.name = "vkCmdSetLineWidth", .caller = _ReturnAddress(), .floats = {width}};
   }

   VkDeviceAddress VKAPI_CALL vkGetBufferDeviceAddress(VkDevice device, const VkBufferDeviceAddressInfo* info)
   {
      *reinterpret_cast<Received*>(device) = {.name = "vkGetBufferDeviceAddress", .caller = _ReturnAddress(), .integers = {uintptr_t(info)}};
      return 0x123456789ABCDEF0;
   }

   VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance*)
   {
      return VK_INCOMPLETE;
   }

   VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice*)
   {
      return VK_INCOMPLETE;
   }

   PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance, const char*)
   {
      return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateInstance);
   }

   PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice, const char*)
   {
      return reinterpret_cast<PFN_vkVoidFunction>(&vkCreateDevice);
   }
}
