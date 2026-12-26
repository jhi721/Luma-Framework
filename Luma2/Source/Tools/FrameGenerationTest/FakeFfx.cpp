// An amd_fidelityfx_framegeneration_vk.dll for ProvidersTest.cpp, with the version, the exports and the Vulkan imports Luma knows. It counts its presents
// and generates nothing.

#include <Windows.h>

#define VK_NO_PROTOTYPES
#include <framegeneration/include/vk/ffx_api_framegeneration_vk.h>
#include <framegeneration/include/ffx_framegeneration.h>

#include "FakeFfx.hpp"

// FakeVulkan.cpp's, called by nothing: the imports are what Luma replaces
extern "C" __declspec(dllimport) VkResult VKAPI_CALL vkQueueSubmit(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);
extern "C" __declspec(dllimport) VkResult VKAPI_CALL vkQueueWaitIdle(VkQueue);
extern "C" __declspec(dllimport) VkResult VKAPI_CALL vkQueuePresentKHR(VkQueue, const VkPresentInfoKHR*);
extern "C" __declspec(dllimport) VkResult VKAPI_CALL vkAcquireNextImageKHR(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t*);
extern "C" __declspec(dllimport) VkResult VKAPI_CALL vkDeviceWaitIdle(VkDevice);

namespace {
FakeFfxState state;
VkQueue game_queue = nullptr;

// AMD's does both on the game's queue when its swapchain is made, configured, waited for and destroyed
void UseGameQueue()
{
   if (!game_queue)
      return;
   vkQueueSubmit(game_queue, 0, nullptr, VK_NULL_HANDLE);
   vkQueueWaitIdle(game_queue);
}

VkResult VKAPI_CALL QueuePresent(VkQueue, const VkPresentInfoKHR*)
{
   state.presents += state.generates ? 2 : 1;
   UseGameQueue();
   return VK_SUCCESS;
}
} // namespace

extern "C" __declspec(dllexport) FakeFfxState* TestGetState()
{
   return &state;
}

extern "C" __declspec(dllexport) void TestImports()
{
   vkQueueSubmit(nullptr, 0, nullptr, VK_NULL_HANDLE);
   vkQueueWaitIdle(nullptr);
   vkQueuePresentKHR(nullptr, nullptr);
   vkAcquireNextImageKHR(nullptr, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_NULL_HANDLE, nullptr);
   vkDeviceWaitIdle(nullptr);
}

ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* desc, const ffxAllocationCallbacks*)
{
   static int contexts = 0;
   *context = &contexts;
   if (desc->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK)
   {
      const auto& swapchain = *reinterpret_cast<ffxCreateContextDescFrameGenerationSwapChainVK*>(desc);
      state.device = swapchain.device;
      state.presents = 0;
      game_queue = swapchain.gameQueue.queue;
      UseGameQueue();
      *swapchain.swapchain = (VkSwapchainKHR)uint64_t(1001);
   }
   return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxDestroyContext(ffxContext*, const ffxAllocationCallbacks*)
{
   UseGameQueue();
   return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxConfigure(ffxContext*, const ffxConfigureDescHeader* desc)
{
   if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION)
   {
      const auto& config = *reinterpret_cast<const ffxConfigureDescFrameGeneration*>(desc);
      state.generates = config.frameGenerationEnabled;
      state.flags = config.flags;
   }
   else if (desc->type == FFX_API_CONFIGURE_DESC_TYPE_FGSWAPCHAIN_REGISTERUIRESOURCE_VK)
      state.ui_images++;
   return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxQuery(ffxContext*, ffxQueryDescHeader* desc)
{
   if (desc->type == FFX_API_QUERY_DESC_TYPE_GET_VERSIONS)
   {
      auto& query = *reinterpret_cast<ffxQueryDescGetVersions*>(desc);
      state.device = static_cast<const VkDeviceContext*>(query.device)->vkDevice;
      *query.outputCount = state.has_versions ? 1 : 0;
      if (query.versionIds)
      {
         query.versionIds[0] = 316;
         query.versionNames[0] = "3.1.6";
      }
      return FFX_API_RETURN_OK;
   }
   if (desc->type == FFX_API_QUERY_DESC_TYPE_FGSWAPCHAIN_FUNCTIONS_VK)
   {
      auto& query = *reinterpret_cast<ffxQueryDescSwapchainReplacementFunctionsVK*>(desc);
      query.pOutDestroySwapchainFFXAPI = [](VkDevice, VkSwapchainKHR, const VkAllocationCallbacks*, void*) {};
      query.pOutQueuePresentKHR = &QueuePresent;
      query.pOutGetLastPresentCountFFXAPI = [](VkSwapchainKHR) { return state.presents; };
      return FFX_API_RETURN_OK;
   }
   return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
}

ffxReturnCode_t ffxDispatch(ffxContext*, const ffxDispatchDescHeader*)
{
   UseGameQueue();
   return FFX_API_RETURN_OK;
}
