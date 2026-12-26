#include "Handlers/Vulkan/VulkanImageHandlers.hpp"

#include <optional>

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#endif

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace {
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace Upgrades = Resources::Upgrade::Vulkan;

// With the usages Luma's own copies of it need
VkImageCreateInfo GetFollowedInfo(const DeviceDispatch& dispatch, const VkImageCreateInfo& info)
{
   return dispatch.objects ? Live::GetCopyableInfo(dispatch, Vk::GetReadableInfo(dispatch, info)) : info;
}

template <typename Info>
void AddPass(const DeviceDispatch& dispatch, const Info& info, VkRenderPass render_pass)
{
   if (dispatch.objects)
      Vk::AddRenderPass(*dispatch.objects, render_pass, info);
   Upgrades::AddRenderPass(dispatch, render_pass, info);
   Variants::OnCreateRenderPass(dispatch, render_pass, info);
}
} // namespace

bool PreDestroyRenderPass(const DeviceDispatch& dispatch, VkDevice, VkRenderPass render_pass, const VkAllocationCallbacks* allocator)
{
   if (dispatch.objects)
      Vk::RemoveRenderPass(dispatch, render_pass);
   Upgrades::RemoveRenderPass(dispatch, render_pass);
   return Variants::KeepRenderPass(dispatch, render_pass, allocator);
}

VkResult CreateImage(const DeviceDispatch& dispatch, VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator, VkImage* image)
{
   const VkImageCreateInfo* const game = info;
   VkImageCreateInfo edited = *info;
   if (CommandEvent<&DeviceFunctions::CreateImage>::IsNeeded())
   {
      Notify(&GameEvents::on_create_image, device, edited);
      info = &edited;
   }
   std::optional<Upgrades::ImageRequest> request(std::in_place, dispatch, *info);
   VkImageCreateInfo used = GetFollowedInfo(dispatch, request->Get());
   // Those Live makes again have memory of their own
   if (request->GetUpgrade() && !Live::IsRepeating() && !Upgrades::FitsToldRequirements(dispatch, *game, used))
   {
      request.emplace(dispatch, *info, false);
      used = GetFollowedInfo(dispatch, request->Get());
   }
   const auto create = [&] {
#if DEVELOPMENT
      return Trace::Stats::Vulkan::TimeMemoryCall(true, Trace::Stats::Vulkan::MemoryCall::CreateImage, [&] { return dispatch.functions.CreateImage(device, &used, allocator, image); });
#else
      return dispatch.functions.CreateImage(device, &used, allocator, image);
#endif
   };
   VkResult result = create();
   if (result != VK_SUCCESS && used.usage != request->Get().usage)
   {
      used = request->Get();
      result = create();
   }
   const bool upgraded = result == VK_SUCCESS;
   if (!upgraded && (request->GetUpgrade() || used.usage != info->usage))
   {
      used = *info;
      result = create();
   }
   if (result != VK_SUCCESS && info != game)
   {
      used = edited = *game;
      result = create();
   }
   if (result != VK_SUCCESS)
      return result;
   if (upgraded)
      Upgrades::AddImage(dispatch, *image, *request, used.usage);
   if (dispatch.objects)
   {
      Vk::AddImage(*dispatch.objects, *image, used, upgraded ? request->GetGameFormat() : VK_FORMAT_UNDEFINED, request->GetOrigin(), upgraded ? request->GetGameExtent() : used.extent);
      Live::AddImage(dispatch, *image, *game, *info, used);
   }
   Notify(&GameEvents::on_init_image, device, *info, *image);
   return result;
}

void GetDeviceImageMemoryRequirements(const DeviceDispatch& dispatch, VkDevice device, const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   // Those of the image Luma will make of it
   VkImageCreateInfo edited = *info->pCreateInfo;
   Notify(&GameEvents::on_create_image, device, edited);
   const Upgrades::ImageRequest request(dispatch, edited);
   const VkImageCreateInfo used = GetFollowedInfo(dispatch, request.Get());
   VkDeviceImageMemoryRequirements changed = *info;
   changed.pCreateInfo = &used;
   dispatch.functions.GetDeviceImageMemoryRequirements(device, &changed, requirements);
   Upgrades::OnTellRequirements(dispatch, *info, requirements->memoryRequirements);
}

void DestroyImage(const DeviceDispatch& dispatch, VkDevice device, VkImage image, const VkAllocationCallbacks* allocator)
{
   if (image != VK_NULL_HANDLE)
      Notify(&GameEvents::on_destroy_image, device, image);
   const bool in_use = !Live::RemoveImage(dispatch, image);
   if (dispatch.objects)
      dispatch.objects->images.Remove(image);
   if (dispatch.upgrades)
      Upgrades::RemoveImage(*dispatch.upgrades, image);
   if (in_use)
      return;
#if DEVELOPMENT
   Trace::Stats::Vulkan::TimeMemoryCall(true, Trace::Stats::Vulkan::MemoryCall::DestroyImage, [&] { return dispatch.functions.DestroyImage(device, image, allocator); });
#else
   dispatch.functions.DestroyImage(device, image, allocator);
#endif
}

VkResult CreateImageView(const DeviceDispatch& dispatch, VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view)
{
   const VkImageViewCreateInfo used = Upgrades::GetViewInfo(dispatch, *info);
   const VkResult result = dispatch.functions.CreateImageView(device, &used, allocator, view);
   if (result != VK_SUCCESS)
      return result;
   if (!Live::AddImageView(dispatch, *view, *info))
   {
      dispatch.functions.DestroyImageView(device, *view, allocator);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   Upgrades::AddImageView(dispatch, *view, *info);
   if (dispatch.objects)
      Vk::AddImageView(*dispatch.objects, *view, used);
   Notify(&GameEvents::on_init_image_view, device, *info, *view);
   return result;
}

void PreDestroyImageView(const DeviceDispatch& dispatch, VkDevice device, VkImageView view, const VkAllocationCallbacks*)
{
   if (view != VK_NULL_HANDLE)
      Notify(&GameEvents::on_destroy_image_view, device, view);
   Live::RemoveImageView(dispatch, view);
   if (dispatch.objects)
      dispatch.objects->image_views.Remove(view);
   Upgrades::RemoveImageView(dispatch, view);
}

void PostCreateRenderPass(const DeviceDispatch& dispatch, VkDevice, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks*, VkRenderPass* render_pass)
{
   AddPass(dispatch, *info, *render_pass);
}

void PostCreateRenderPass2(const DeviceDispatch& dispatch, VkDevice, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks*, VkRenderPass* render_pass)
{
   AddPass(dispatch, *info, *render_pass);
}

VkResult CreateFramebuffer(const DeviceDispatch& dispatch, VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer)
{
   VkFramebufferCreateInfo used = *info;
   if (!Upgrades::PrepareFramebuffer(dispatch, used))
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const VkResult result = dispatch.functions.CreateFramebuffer(device, &used, allocator, framebuffer);
   if (result != VK_SUCCESS)
      return result;
   Upgrades::AddFramebuffer(dispatch, *framebuffer, *info);
   Live::AddFramebuffer(dispatch, *framebuffer, *info);
   used.renderPass = info->renderPass;
   if (dispatch.objects)
      Vk::AddFramebuffer(*dispatch.objects, *framebuffer, used);
   return result;
}

void PreDestroyFramebuffer(const DeviceDispatch& dispatch, VkDevice, VkFramebuffer framebuffer, const VkAllocationCallbacks*)
{
   if (dispatch.objects)
      dispatch.objects->framebuffers.Remove(framebuffer);
   Live::RemoveFramebuffer(dispatch, framebuffer);
   Upgrades::RemoveFramebuffer(dispatch, framebuffer);
}

VkResult CreateSampler(const DeviceDispatch& dispatch, VkDevice device, const VkSamplerCreateInfo* info, const VkAllocationCallbacks* allocator, VkSampler* sampler)
{
   VkSamplerCreateInfo edited = *info;
   Notify(&GameEvents::on_create_sampler, device, edited);
   const VkResult result = dispatch.functions.CreateSampler(device, &edited, allocator, sampler);
   if (result == VK_SUCCESS && dispatch.objects)
      Vk::AddSampler(*dispatch.objects, *sampler, edited);
   return result;
}

void PreDestroySampler(const DeviceDispatch& dispatch, VkDevice, VkSampler sampler, const VkAllocationCallbacks*)
{
   if (dispatch.objects && sampler != VK_NULL_HANDLE)
      dispatch.objects->samplers.Remove(sampler);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
