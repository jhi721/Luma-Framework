// A Vulkan layer below the validation one that refuses render passes, framebuffers, graphics pipelines, swapchains and memory when the test asks for it, as a driver without memory does
#include <atomic>
#include <cstring>

#include "VulkanLayer.hpp"

namespace {
enum class SwapchainRefusal
{
   None,
   ByDriver, // It retires the old swapchain
   BeforeDriver, // As a layer or an overlay does: the old one stays
};

std::atomic<int> passes_left = 0; // The call that reaches 0 is refused
std::atomic<int> framebuffers_left = 0;
std::atomic<int> pipelines_left = 0;
std::atomic<int> pipelines_refused = 0; // After that one
std::atomic<VkResult> memory_refusal = VK_SUCCESS;
std::atomic<SwapchainRefusal> swapchain_refusal = SwapchainRefusal::None;

std::atomic<int> submits_left = 0;
std::atomic<int> allocations_left = 0; // Until `allocations_refused` begins to count
std::atomic<int> allocations_refused = 0;

bool IsRefused(std::atomic<int>& left)
{
   return left > 0 && --left == 0;
}

VkResult VKAPI_CALL CreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* allocator, VkRenderPass* pass)
{
   return IsRefused(passes_left) ? VK_ERROR_OUT_OF_HOST_MEMORY : NEXT(device, vkCreateRenderPass)(device, info, allocator, pass);
}

VkResult VKAPI_CALL CreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* allocator, VkRenderPass* pass)
{
   return IsRefused(passes_left) ? VK_ERROR_OUT_OF_HOST_MEMORY : NEXT(device, vkCreateRenderPass2)(device, info, allocator, pass);
}

VkResult VKAPI_CALL CreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer)
{
   return IsRefused(framebuffers_left) ? VK_ERROR_OUT_OF_HOST_MEMORY : NEXT(device, vkCreateFramebuffer)(device, info, allocator, framebuffer);
}

VkResult VKAPI_CALL CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* allocator,
   VkPipeline* pipelines)
{
   if (!IsRefused(pipelines_left) && (pipelines_left > 0 || pipelines_refused <= 0 || pipelines_refused-- <= 0))
      return NEXT(device, vkCreateGraphicsPipelines)(device, cache, count, infos, allocator, pipelines);
   for (uint32_t i = 0; i < count; i++)
      pipelines[i] = VK_NULL_HANDLE;
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

VkResult VKAPI_CALL AllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory)
{
   if (allocations_refused > 0 && allocations_left-- <= 0)
   {
      allocations_refused--;
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   const VkResult refusal = memory_refusal;
   return refusal != VK_SUCCESS ? refusal : NEXT(device, vkAllocateMemory)(device, info, allocator, memory);
}

VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* infos, VkFence fence)
{
   return IsRefused(submits_left) ? VK_ERROR_OUT_OF_DEVICE_MEMORY : NEXT(queue, vkQueueSubmit)(queue, count, infos, fence);
}

VkResult VKAPI_CALL CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* allocator, VkSwapchainKHR* swapchain)
{
   const SwapchainRefusal refusal = swapchain_refusal.exchange(SwapchainRefusal::None);
   if (refusal == SwapchainRefusal::BeforeDriver)
      return VK_ERROR_INITIALIZATION_FAILED;
   const DriversCall call;
   const VkResult result = NEXT(device, vkCreateSwapchainKHR)(device, info, allocator, swapchain);
   if (refusal == SwapchainRefusal::None || result != VK_SUCCESS)
      return result;
   NEXT(device, vkDestroySwapchainKHR)(device, *swapchain, allocator);
   *swapchain = VK_NULL_HANDLE;
   return VK_ERROR_INITIALIZATION_FAILED;
}
} // namespace

PFN_vkVoidFunction FindOwn(const char* name)
{
#define OWN(function)                     \
   if (strcmp(name, "vk" #function) == 0) \
      return reinterpret_cast<PFN_vkVoidFunction>(&function);
   OWN(CreateRenderPass)
   OWN(CreateRenderPass2)
   OWN(CreateFramebuffer)
   OWN(CreateGraphicsPipelines)
   OWN(CreateSwapchainKHR)
   OWN(AllocateMemory)
   OWN(QueueSubmit)
#undef OWN
   return nullptr;
}

void OnDestroyDevice(const Device&) {}

// The n-th render pass, and the n-th framebuffer, made from now on is refused. 0: none.
EXPORT void Refuse(int pass, int framebuffer)
{
   passes_left = pass;
   framebuffers_left = framebuffer;
}

// The same for the calls that make graphics pipelines, and for the `more` calls after it
EXPORT void RefusePipelines(int call, int more)
{
   pipelines_refused = 0;
   pipelines_left = call;
   pipelines_refused = more;
}

// All memory from now on, with this result. VK_SUCCESS: none.
EXPORT void RefuseMemory(VkResult result)
{
   memory_refusal = result;
}

// `refused` allocations after the next `passed` ones, for lack of the device's memory
EXPORT void RefuseAllocations(int passed, int refused)
{
   allocations_refused = 0;
   allocations_left = passed;
   allocations_refused = refused;
}

// The n-th vkQueueSubmit from now on
EXPORT void RefuseSubmits(int submit)
{
   submits_left = submit;
}

// The next swapchain, by the driver or before it
EXPORT void RefuseSwapchain(bool by_driver)
{
   swapchain_refusal = by_driver ? SwapchainRefusal::ByDriver : SwapchainRefusal::BeforeDriver;
}
