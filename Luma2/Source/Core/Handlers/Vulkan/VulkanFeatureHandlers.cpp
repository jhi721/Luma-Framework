#include "Handlers/Vulkan/VulkanFeatureHandlers.hpp"

#include <algorithm>
#include <array>

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Game/GameRegistry.hpp"
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"
#include "Validation/Validation.hpp"

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace {
using Hooks::Vulkan::Function;

// The replaced shaders' functions
constexpr std::array REPLACEMENT_FUNCTIONS = std::to_array<std::string_view>({"vkCreateShaderModule", "vkDestroyShaderModule", "vkGetShaderModuleCreateInfoIdentifierEXT", "vkCreateGraphicsPipelines", "vkCreateComputePipelines",
   "vkDestroyPipeline", "vkCreateDescriptorSetLayout", "vkDestroyDescriptorSetLayout", "vkCreatePipelineLayout", "vkDestroyPipelineLayout", "vkCreateRenderPass",
   "vkCreateRenderPass2", "vkDestroyRenderPass", "vkBeginCommandBuffer", "vkEndCommandBuffer", "vkCmdBindPipeline", "vkCmdBindDescriptorSets", "vkCmdBindDescriptorSets2", "vkCmdPushDescriptorSet",
   "vkCmdPushDescriptorSet2", "vkCmdPushDescriptorSetWithTemplate", "vkCmdPushDescriptorSetWithTemplate2", "vkCreateShadersEXT",
   "vkCmdBindShadersEXT", "vkCmdBindDescriptorBuffersEXT", "vkCmdSetDescriptorBufferOffsetsEXT", "vkCmdSetDescriptorBufferOffsets2EXT",
   "vkCmdBindDescriptorBufferEmbeddedSamplersEXT", "vkCmdBindDescriptorBufferEmbeddedSamplers2EXT", "vkCmdPushDataEXT", "vkCmdExecuteGeneratedCommandsEXT",
   "vkCmdExecuteGeneratedCommandsNV", "vkCmdPreprocessGeneratedCommandsEXT", "vkDestroyShaderEXT"});
// What the texture upgrades need besides them
constexpr std::array UPGRADE_FUNCTIONS = std::to_array<std::string_view>({"vkWriteResourceDescriptorsEXT", "vkCreateImage", "vkGetDeviceImageMemoryRequirements", "vkDestroyImage",
   "vkCreateImageView", "vkDestroyImageView", "vkCreateFramebuffer", "vkDestroyFramebuffer", "vkCmdBeginRenderPass",
   "vkCmdBeginRenderPass2", "vkCmdEndRenderPass", "vkCmdEndRenderPass2", "vkCmdBeginRendering", "vkCmdEndRendering", "vkCmdEndRendering2", "vkCreateCommandPool",
   "vkAllocateCommandBuffers", "vkFreeCommandBuffers", "vkResetCommandBuffer", "vkResetCommandPool", "vkDestroyCommandPool", "vkCmdExecuteCommands", "vkCmdCopyImage", "vkCmdBlitImage", "vkCmdResolveImage",
   "vkCmdCopyBufferToImage", "vkCmdCopyImageToBuffer", "vkCmdCopyImage2", "vkCmdBlitImage2", "vkCmdResolveImage2", "vkCmdCopyBufferToImage2", "vkCmdCopyImageToBuffer2",
   "vkCmdClearAttachments", "vkCmdClearColorImage", "vkCmdClearDepthStencilImage"});

// What the game's events need, and nothing else but for the first
constexpr std::array EVENT_FUNCTIONS = std::to_array<std::string_view>({"vkCmdBindVertexBuffers", "vkCmdBindIndexBuffer", "vkCmdBindIndexBuffer2"});

// Whether an event the game's module set runs in the function
bool HasEvents(std::string_view name)
{
   struct Entry
   {
      std::string_view name;
      bool (*is_needed)();
   };

#define LUMA_EVENT_ENTRY(group, name) Entry{"vk" #name, &CommandEvent<&DeviceFunctions::name>::IsNeeded},
   static const std::array ENTRIES = {LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_EVENT_ENTRY)};
#undef LUMA_EVENT_ENTRY
   const auto entry = std::ranges::find(ENTRIES, name, &Entry::name);
   return entry != ENTRIES.end() && entry->is_needed();
}
} // namespace

bool IsHooked(Function function, std::string_view name, const Hooks::Vulkan::Functions& requested)
{
   if (HasEvents(name) || function == Function::Queue)
      return true;
   // Any command may be for a part of Luma's
   if (SplitsCommandBuffers() && (function == Function::CommandBuffer || name.starts_with("vkCmd")))
      return true;
   if (!requested.test(size_t(function)))
      return false;
   // A pass of Luma's binds the vertex buffers with dynamic strides again, the motion vectors draw with all of them
   if (std::ranges::contains(EVENT_FUNCTIONS, name))
      return Effects::MotionVectors::Vulkan::IsConfigured() || (name == "vkCmdBindVertexBuffers" && Game::Registry::HasVulkanDrawCallbacks());
   if (std::ranges::contains(REPLACEMENT_FUNCTIONS, name) || (Resources::Mirrors::IsNeeded() && std::ranges::contains(UPGRADE_FUNCTIONS, name)))
      return true;
   // The replaced shaders' set is bound ahead of them
   if (function == Function::Draw || function == Function::Dispatch)
      return true;
#if !DEVELOPMENT
   if (name == "vkAllocateMemory") // Only counted
      return false;
   // A fill may reach Luma's descriptors behind the game's heaps
   if (name == "vkCmdFillBuffer")
      return Vk::IsNeeded();
   if (Resources::Bindings::GetOptions().track_uploads &&
      (name == "vkCmdCopyBuffer" || name == "vkCmdCopyBuffer2" || name == "vkCmdUpdateBuffer" || name == "vkCmdCopyImageToBuffer" || name == "vkCmdCopyImageToBuffer2"))
      return true;
   // The vertices they write may be others in each frame
   if (name == "vkCmdCopyBuffer" || name == "vkCmdCopyBuffer2" || name == "vkCmdUpdateBuffer")
      return Effects::MotionVectors::Vulkan::IsConfigured();
   if (function == Function::Copy || function == Function::Clear)
      return false;
#endif
   return Vk::IsNeeded();
}

bool UsesFrameGeneration()
{
   return Effects::FG::IsNeeded();
}

bool ReportsLostDevice()
{
   return Validation::WantsDred();
}

bool SplitsCommandBuffers()
{
   return Vk::Splits::IsEnabled();
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
