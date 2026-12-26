// A libxess.dll for ProvidersTest.cpp: takes a while for each call and counts those that overlap, which XeSS doesn't allow. Refuses a responsive mask.

#include <atomic>

#include <Windows.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "../../../../Source/External/XeSS/inc/xess/xess_vk.h"

namespace {
std::atomic<int> inside = 0, overlaps = 0, inits = 0;
std::atomic<void (*)()> submit = nullptr;
std::atomic<bool (*)(void*, VkCommandBuffer, bool)> execute = nullptr;

struct Call
{
   Call()
   {
      if (inside.fetch_add(1) != 0)
         overlaps++;
      Sleep(2);
   }

   ~Call() { inside--; }
};
} // namespace

#pragma comment(linker, "/export:TestReadFeatures /export:TestGetOverlaps /export:TestGetInits /export:TestSetSubmit /export:TestSetExecute")
#pragma comment(linker, "/export:xessGetVersion /export:xessVKGetRequiredInstanceExtensions /export:xessVKGetRequiredDeviceExtensions /export:xessVKGetRequiredDeviceFeatures")
#pragma comment(linker, "/export:xessVKCreateContext /export:xessVKInit /export:xessVKExecute /export:xessDestroyContext /export:xessGetOptimalInputResolution")
#pragma comment(linker, "/export:xessSetVelocityScale /export:xessSetExposureMultiplier")

extern "C"
{
   // Luma's reading of the features, which are in the library's memory
   void TestReadFeatures()
   {
      const Call call;
   }

   int TestGetOverlaps()
   {
      return overlaps;
   }

   int TestGetInits()
   {
      return inits;
   }

   // What an init does on the game's queue, null for nothing
   void TestSetSubmit(void (*function)())
   {
      submit = function;
   }

   // What an execution does with the context, the command buffer and whether it resets the history: false for an error
   void TestSetExecute(bool (*function)(void*, VkCommandBuffer, bool))
   {
      execute = function;
   }

   xess_result_t xessGetVersion(xess_version_t* version)
   {
      const Call call;
      *version = {.major = 2};
      return XESS_RESULT_SUCCESS;
   }

   xess_result_t xessVKGetRequiredInstanceExtensions(uint32_t* count, const char* const**, uint32_t* version)
   {
      const Call call;
      *count = 0;
      *version = VK_API_VERSION_1_1;
      return XESS_RESULT_SUCCESS;
   }

   xess_result_t xessVKGetRequiredDeviceExtensions(VkInstance, VkPhysicalDevice, uint32_t* count, const char* const**)
   {
      const Call call;
      *count = 0;
      return XESS_RESULT_SUCCESS;
   }

   xess_result_t xessVKGetRequiredDeviceFeatures(VkInstance, VkPhysicalDevice, void** features)
   {
      const Call call;
      *features = nullptr;
      return XESS_RESULT_SUCCESS;
   }

   xess_result_t xessVKCreateContext(VkInstance, VkPhysicalDevice, VkDevice, xess_context_handle_t* context)
   {
      const Call call;
      *context = reinterpret_cast<xess_context_handle_t>(new int);
      return XESS_RESULT_SUCCESS;
   }

   xess_result_t xessVKInit(xess_context_handle_t, const xess_vk_init_params_t* params)
   {
      const Call call;
      inits++;
      if (const auto function = submit.load())
         function();
      return params->initFlags & XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK ? XESS_RESULT_ERROR_UNSUPPORTED : XESS_RESULT_SUCCESS;
   }

   xess_result_t xessVKExecute(xess_context_handle_t context, VkCommandBuffer command_buffer, const xess_vk_execute_params_t* params)
   {
      const Call call;
      const auto function = execute.load();
      return !function || function(context, command_buffer, params->resetHistory != 0) ? XESS_RESULT_SUCCESS : XESS_RESULT_ERROR_UNKNOWN;
   }

   xess_result_t xessDestroyContext(xess_context_handle_t)
   {
      const Call call;
      return XESS_RESULT_SUCCESS;
   }

   xess_result_t xessGetOptimalInputResolution(xess_context_handle_t, const xess_2d_t* output, xess_quality_settings_t, xess_2d_t* optimal, xess_2d_t* minimum, xess_2d_t* maximum)
   {
      *optimal = *minimum = *maximum = *output;
      return XESS_RESULT_SUCCESS;
   }

   xess_result_t xessSetVelocityScale(xess_context_handle_t, float, float)
   {
      return XESS_RESULT_SUCCESS;
   }

   xess_result_t xessSetExposureMultiplier(xess_context_handle_t, float)
   {
      return XESS_RESULT_SUCCESS;
   }
}
