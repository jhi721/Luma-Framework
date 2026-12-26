#include <optional>
#include <span>

#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#endif

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
// With the usages Luma's own copies of it need
VkImageCreateInfo GetFollowedInfo(const Context& context, const VkImageCreateInfo& info)
{
   return context.followed ? Live::GetCopyableInfo(*context.dispatch, Vk::GetReadableInfo(*context.dispatch, info)) : info;
}

template <typename Info>
VkResult CreatePass(VkDevice device, VkResult (VKAPI_PTR* DeviceFunctions::*create)(VkDevice, const Info*, const VkAllocationCallbacks*, VkRenderPass*), const Info* info,
   const VkAllocationCallbacks* allocator, VkRenderPass* render_pass)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   const VkResult result = (context->functions.*create)(device, info, allocator, render_pass);
   if (result != VK_SUCCESS || !context.from_game)
      return result;
   LUMA_FOLLOW(Vk::AddRenderPass(*context->objects, *render_pass, *info))
   Upgrades::AddRenderPass(*context.dispatch, *render_pass, *info);
   Variants::OnCreateRenderPass(*context.dispatch, *render_pass, *info);
   return result;
}
} // namespace

void VKAPI_CALL DetourDestroyRenderPass(VkDevice device, VkRenderPass render_pass, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   LUMA_FOLLOW(Vk::RemoveRenderPass(*context.dispatch, render_pass))
   if (context.from_game)
      Upgrades::RemoveRenderPass(*context.dispatch, render_pass);
   if (context.from_game && Variants::KeepRenderPass(*context.dispatch, render_pass, allocator))
      return;
   context->functions.DestroyRenderPass(device, render_pass, allocator);
}

VkResult VKAPI_CALL DetourCreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator, VkImage* image)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.CreateImage(device, info, allocator, image);
   const VkImageCreateInfo* const game = info;
   VkImageCreateInfo edited = *info;
   if (CommandEvent<&DeviceFunctions::CreateImage>::IsNeeded())
   {
      Notify(&GameEvents::on_create_image, device, edited);
      info = &edited;
   }
   std::optional<Upgrades::ImageRequest> request(std::in_place, *context.dispatch, *info);
   VkImageCreateInfo used = GetFollowedInfo(context, request->Get());
   // Those Live makes again have memory of their own
   if (request->GetUpgrade() && !Live::IsRepeating() && !Upgrades::FitsToldRequirements(*context.dispatch, *game, used))
   {
      request.emplace(*context.dispatch, *info, false);
      used = GetFollowedInfo(context, request->Get());
   }
   const auto create = [&] { return LUMA_TIME(CreateImage, context->functions.CreateImage(device, &used, allocator, image)); };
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
      Upgrades::AddImage(*context.dispatch, *image, *request, used.usage);
   LUMA_FOLLOW(Vk::AddImage(*context->objects, *image, used, upgraded ? request->GetGameFormat() : VK_FORMAT_UNDEFINED, request->GetOrigin(), upgraded ? request->GetGameExtent() : used.extent);
      Live::AddImage(*context.dispatch, *image, *game, *info, used))
   Notify(&GameEvents::on_init_image, device, *info, *image);
   return result;
}

void VKAPI_CALL DetourGetDeviceImageMemoryRequirements(VkDevice device, const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   LUMA_CONTEXT(device)
   if (!context.from_game)
      return context->functions.GetDeviceImageMemoryRequirements(device, info, requirements);
   // Those of the image Luma will make of it
   VkImageCreateInfo edited = *info->pCreateInfo;
   Notify(&GameEvents::on_create_image, device, edited);
   const Upgrades::ImageRequest request(*context.dispatch, edited);
   const VkImageCreateInfo used = GetFollowedInfo(context, request.Get());
   VkDeviceImageMemoryRequirements changed = *info;
   changed.pCreateInfo = &used;
   context->functions.GetDeviceImageMemoryRequirements(device, &changed, requirements);
   Upgrades::OnTellRequirements(*context.dispatch, *info, requirements->memoryRequirements);
}

void VKAPI_CALL DetourDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && image != VK_NULL_HANDLE)
      Notify(&GameEvents::on_destroy_image, device, image);
   const bool in_use = context.from_game && !Live::RemoveImage(*context.dispatch, image);
   LUMA_FOLLOW(context->objects->images.Remove(image))
   if (context.from_game && context->upgrades)
      Upgrades::RemoveImage(*context->upgrades, image);
   if (!in_use)
      LUMA_TIME(DestroyImage, context->functions.DestroyImage(device, image, allocator));
}

VkResult VKAPI_CALL DetourCreateImageView(VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.CreateImageView(device, info, allocator, view);
   const VkImageViewCreateInfo used = Upgrades::GetViewInfo(*context.dispatch, *info);
   const VkResult result = context->functions.CreateImageView(device, &used, allocator, view);
   if (result != VK_SUCCESS)
      return result;
   if (!Live::AddImageView(*context.dispatch, *view, *info))
   {
      context->functions.DestroyImageView(device, *view, allocator);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   Upgrades::AddImageView(*context.dispatch, *view, *info);
   LUMA_FOLLOW(Vk::AddImageView(*context->objects, *view, used))
   Notify(&GameEvents::on_init_image_view, device, *info, *view);
   return result;
}

void VKAPI_CALL DetourDestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   if (context.from_game && view != VK_NULL_HANDLE)
      Notify(&GameEvents::on_destroy_image_view, device, view);
   if (context.from_game)
      Live::RemoveImageView(*context.dispatch, view);
   LUMA_FOLLOW(context->objects->image_views.Remove(view))
   if (context.from_game)
      Upgrades::RemoveImageView(*context.dispatch, view);
   context->functions.DestroyImageView(device, view, allocator);
}

VkResult VKAPI_CALL DetourCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* info, const VkAllocationCallbacks* allocator, VkRenderPass* render_pass)
{
   return CreatePass(device, &DeviceFunctions::CreateRenderPass, info, allocator, render_pass);
}

VkResult VKAPI_CALL DetourCreateRenderPass2(VkDevice device, const VkRenderPassCreateInfo2* info, const VkAllocationCallbacks* allocator, VkRenderPass* render_pass)
{
   return CreatePass(device, &DeviceFunctions::CreateRenderPass2, info, allocator, render_pass);
}

VkResult VKAPI_CALL DetourCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   if (!context.from_game)
      return context->functions.CreateFramebuffer(device, info, allocator, framebuffer);
   VkFramebufferCreateInfo used = *info;
   if (!Upgrades::PrepareFramebuffer(*context.dispatch, used))
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const VkResult result = context->functions.CreateFramebuffer(device, &used, allocator, framebuffer);
   if (result != VK_SUCCESS)
      return result;
   Upgrades::AddFramebuffer(*context.dispatch, *framebuffer, *info);
   Live::AddFramebuffer(*context.dispatch, *framebuffer, *info);
   used.renderPass = info->renderPass;
   LUMA_FOLLOW(Vk::AddFramebuffer(*context->objects, *framebuffer, used))
   return result;
}

void VKAPI_CALL DetourDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks* allocator)
{
   LUMA_CONTEXT(device)
   LUMA_FOLLOW(context->objects->framebuffers.Remove(framebuffer))
   if (context.from_game)
      Live::RemoveFramebuffer(*context.dispatch, framebuffer);
   if (context.from_game)
      Upgrades::RemoveFramebuffer(*context.dispatch, framebuffer);
   context->functions.DestroyFramebuffer(device, framebuffer, allocator);
}

LUMA_DESTROY_DETOUR(DestroySampler, VkSampler, context->objects->samplers.Remove(handle))

VkResult VKAPI_CALL DetourCreateSampler(VkDevice device, const VkSamplerCreateInfo* info, const VkAllocationCallbacks* allocator, VkSampler* sampler)
{
   LUMA_CONTEXT(device, VK_ERROR_DEVICE_LOST)
   VkSamplerCreateInfo edited = *info;
   if (context.from_game)
      Notify(&GameEvents::on_create_sampler, device, edited);
   const VkResult result = context->functions.CreateSampler(device, &edited, allocator, sampler);
   if (result == VK_SUCCESS && context.followed)
      Vk::AddSampler(*context->objects, *sampler, edited);
   return result;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
