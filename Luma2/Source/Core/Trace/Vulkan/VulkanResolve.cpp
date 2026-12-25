#include "Trace/Vulkan/VulkanResolve.hpp"

#if DEVELOPMENT
#include <memory>
#include <utility>

#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Trace {
namespace Readback {
namespace Vulkan {
namespace {
using Hooks::Vulkan::DeviceFunctions;
using Resources::Vulkan::Owned;
using Resources::Vulkan::Owner;
using Trace::Vulkan::DeviceDispatch;
using Trace::Vulkan::Image;

// Why render passes can't resolve depth, null if they can: 1.2's do, or an extension's that isn't known to be enabled on an older device
const char* FindDepthResolveProblem(const DeviceDispatch& dispatch)
{
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   if (!instance)
      return "a multisampled depth can't be resolved: the device's Vulkan instance isn't known";
   VkPhysicalDeviceProperties properties = {};
   instance->get_physical_device_properties(dispatch.physical_device, &properties);
   if (instance->api_version < VK_API_VERSION_1_2)
      return "a multisampled depth can only be resolved with Vulkan 1.2, and the game asks for an older one";
   if (properties.apiVersion < VK_API_VERSION_1_2)
      return "a multisampled depth can only be resolved with Vulkan 1.2, which the device doesn't have";
   return dispatch.functions.CreateRenderPass2 ? nullptr : "a multisampled depth can't be resolved: the driver has no vkCreateRenderPass2";
}

// An empty pass that resolves the image at its end
bool RecordDepthResolve(const DeviceDispatch& dispatch, const std::shared_ptr<Owner>& owner, VkCommandBuffer command_buffer, const Image& image, const VkImageSubresourceRange& range, VkImageLayout layout,
   Resolved& resolved)
{
   const VkImageAspectFlags aspects = Utils::Format::Vulkan::GetAspects(image.format);
   const auto create_view = [&](VkImage viewed, uint32_t mip, uint32_t layer) {
      return Resources::Allocator::Vulkan::CreateView(
         owner, viewed, VK_IMAGE_VIEW_TYPE_2D_ARRAY, image.format, {aspects, mip, 1, layer, range.layerCount}, resolved.objects.emplace_back());
   };
   const VkImageView views[] = {create_view(image.handle, range.baseMipLevel, range.baseArrayLayer), create_view(resolved.image.handle, 0, 0)};
   if (views[0] == VK_NULL_HANDLE || views[1] == VK_NULL_HANDLE)
      return false;
   const VkAttachmentDescription2 attachments[] = {
      {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2,
         .format = image.format,
         .samples = image.samples,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = layout,
         .finalLayout = layout},
      {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2,
         .format = image.format,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
   };
   const VkAttachmentReference2 source = {
      .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, .attachment = 0, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .aspectMask = aspects};
   const VkAttachmentReference2 target = {
      .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, .attachment = 1, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .aspectMask = aspects};
   // The mode every device has
   const VkSubpassDescriptionDepthStencilResolve resolve = {.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE,
      .depthResolveMode = aspects & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_NONE,
      .stencilResolveMode = aspects & VK_IMAGE_ASPECT_STENCIL_BIT ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_NONE,
      .pDepthStencilResolveAttachment = &target};
   const VkSubpassDescription2 subpass = {
      .sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, .pNext = &resolve, .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .pDepthStencilAttachment = &source};
   const VkSubpassDependency2 dependencies[] = {
      {.sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2,
         .srcSubpass = VK_SUBPASS_EXTERNAL,
         .dstSubpass = 0,
         .srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT},
      {.sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2,
         .srcSubpass = 0,
         .dstSubpass = VK_SUBPASS_EXTERNAL,
         .srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT},
   };
   const VkRenderPassCreateInfo2 pass_info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2,
      .attachmentCount = 2,
      .pAttachments = attachments,
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = 2,
      .pDependencies = dependencies};
   VkRenderPass pass = VK_NULL_HANDLE;
   if (dispatch.functions.CreateRenderPass2(dispatch.device, &pass_info, nullptr, &pass) != VK_SUCCESS)
      return false;
   resolved.objects.emplace_back(owner, &DeviceFunctions::DestroyRenderPass, pass);
   const VkFramebufferCreateInfo framebuffer_info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = pass,
      .attachmentCount = 2,
      .pAttachments = views,
      .width = image.extent.width,
      .height = image.extent.height,
      .layers = range.layerCount};
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   if (dispatch.functions.CreateFramebuffer(dispatch.device, &framebuffer_info, nullptr, &framebuffer) != VK_SUCCESS)
      return false;
   resolved.objects.emplace_back(owner, &DeviceFunctions::DestroyFramebuffer, framebuffer);
   const VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = pass,
      .framebuffer = framebuffer,
      .renderArea = {{0, 0}, {image.extent.width, image.extent.height}}};
   dispatch.functions.CmdBeginRenderPass(command_buffer, &begin, VK_SUBPASS_CONTENTS_INLINE);
   dispatch.functions.CmdEndRenderPass(command_buffer);
   return true;
}

void RecordColorResolve(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Image& image, const VkImageSubresourceRange& range, VkImageLayout layout,
   VkImage resolved)
{
   const VkImageSubresourceRange source = {VK_IMAGE_ASPECT_COLOR_BIT, range.baseMipLevel, 1, range.baseArrayLayer, range.layerCount};
   const VkImageSubresourceRange target = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, range.layerCount};
   Tracking::Vulkan::MoveImage(dispatch, command_buffer, image.handle, source, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   Tracking::Vulkan::MoveImage(dispatch, command_buffer, resolved, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   const VkImageResolve region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, range.baseMipLevel, range.baseArrayLayer, range.layerCount},
      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, range.layerCount},
      .extent = image.extent};
   dispatch.functions.CmdResolveImage(command_buffer, image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, resolved, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
   Tracking::Vulkan::MoveImage(dispatch, command_buffer, resolved, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   Tracking::Vulkan::MoveImage(dispatch, command_buffer, image.handle, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout);
}
} // namespace

std::expected<Resolved, std::string> Resolve(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Image& image, const VkImageSubresourceRange& range,
   VkImageLayout layout)
{
   const VkImageAspectFlags aspects = Utils::Format::Vulkan::GetAspects(image.format);
   const bool is_color = aspects == VK_IMAGE_ASPECT_COLOR_BIT;
   if (const char* const problem = is_color ? nullptr : FindDepthResolveProblem(dispatch))
      return std::unexpected(problem);
   // The other aspect's isn't known
   if (!is_color && aspects == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) &&
      (layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL || layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL || layout == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL ||
         layout == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL))
      return std::unexpected("a multisampled depth stencil image whose aspects are in layouts of their own isn't read back");
   const std::shared_ptr<Owner>& owner = Resources::Database::Vulkan::GetOwner(dispatch);
   auto allocated = Resources::Allocator::Vulkan::Allocate(owner,
      {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .imageType = VK_IMAGE_TYPE_2D,
         .format = image.format,
         .extent = image.extent,
         .mipLevels = 1,
         .arrayLayers = range.layerCount,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VkImageUsageFlags(is_color ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)});
   Resolved resolved;
   if (allocated)
      resolved.image = std::move(*allocated);
   if (!allocated || (!is_color && !RecordDepthResolve(dispatch, owner, command_buffer, image, range, layout, resolved)))
      return std::unexpected("the image to resolve the multisampled one to couldn't be created");
   if (is_color)
      RecordColorResolve(dispatch, command_buffer, image, range, layout, resolved.image.handle);
   return resolved;
}
} // namespace Vulkan
} // namespace Readback
} // namespace Trace
} // namespace Luma
#endif
