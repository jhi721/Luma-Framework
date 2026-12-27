#include "Handlers/Vulkan/VulkanFeatureHandlers.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <unordered_set>

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Game/GameRegistry.hpp"
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Log/Log.hpp"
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

// The motion vectors need these hooked, and Luma's passes need the first one too. The game's events can ask for them like for any function.
constexpr std::array EVENT_FUNCTIONS = std::to_array<std::string_view>({"vkCmdBindVertexBuffers", "vkCmdBindIndexBuffer", "vkCmdBindIndexBuffer2"});
} // namespace

bool IsHooked(Function function, std::string_view name, bool has_events, const Hooks::Vulkan::Functions& requested)
{
   if (has_events || function == Function::Queue)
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

void ReportUntraced([[maybe_unused]] std::string_view name)
{
#if DEVELOPMENT
   constexpr std::array UNTRACED = std::to_array<std::string_view>({"vkCmdTraceRaysNV", "vkCmdDispatchGraphAMDX", "vkCmdDispatchGraphIndirectAMDX", "vkCmdDispatchGraphIndirectCountAMDX", "vkCmdCopyMemoryKHR", "vkCmdCopyMemoryToImageKHR", "vkCmdCopyImageToMemoryKHR", "vkCmdCopyMemoryIndirectKHR", "vkCmdCopyMemoryToImageIndirectKHR"});
   if (!std::ranges::contains(UNTRACED, name))
      return;
   static std::mutex mutex;
   static std::unordered_set<std::string> reported;
   std::scoped_lock lock(mutex);
   if (reported.emplace(name).second)
      Log::Info("Vulkan: the game loaded {}, which the trace doesn't follow yet: what it does with it isn't captured", name);
#endif
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
