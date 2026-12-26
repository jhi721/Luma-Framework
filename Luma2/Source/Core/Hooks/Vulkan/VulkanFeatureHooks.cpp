#include "Hooks/Vulkan/VulkanFeatureHooks.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanSplitHooks.hpp"
#include "Hooks/Vulkan/VulkanUnmovedDetours.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
Functions feature_functions;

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

// The others are hooked only when what the game binds is followed (Tracking::Vulkan::IsNeeded), and copies and clears then only for the trace
bool IsHooked(Function function, std::string_view name, bool event_needs)
{
   if (event_needs || function == Function::Queue)
      return true;
   // Any command may be for a part of Luma's
   if (Vk::Splits::IsEnabled() && (function == Function::CommandBuffer || name.starts_with("vkCmd")))
      return true;
   if (!feature_functions.test(size_t(function)))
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
} // namespace

void SetFeatureFunctions(const Functions& functions)
{
   feature_functions = functions;
}

PFN_vkVoidFunction LookupFeatureDetour(std::string_view name)
{
   struct Entry
   {
      Function function;
      std::string_view name;
      PFN_vkVoidFunction detour;
      bool (*event_needs)();
   };

#define LUMA_DETOUR_ENTRY(group, name) Entry{Function::group, "vk" #name, reinterpret_cast<PFN_vkVoidFunction>(&Detour##name), &CommandEvent<&DeviceFunctions::name>::IsNeeded},
   static const std::array ENTRIES = {LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_DETOUR_ENTRY)};
#undef LUMA_DETOUR_ENTRY
   auto entry = std::ranges::find(ENTRIES, name, &Entry::name);
   for (const std::string_view suffix : {"KHR", "EXT", "AMD"})
   {
      if (entry == ENTRIES.end() && name.ends_with(suffix))
         entry = std::ranges::find(ENTRIES, name.substr(0, name.size() - suffix.size()), &Entry::name);
   }
   if (entry != ENTRIES.end() && IsHooked(entry->function, entry->name, entry->event_needs()))
      return entry->detour;
   return Vk::Splits::IsEnabled() ? LookupSplitDetour(name) : nullptr;
}

template <>
inline constexpr bool NEEDS_CALLER<&DetourMapMemory> = true;
template <>
inline constexpr bool NEEDS_CALLER<&DetourUnmapMemory> = true;
template <>
inline constexpr bool NEEDS_CALLER<&DetourMapMemory2> = true;
template <>
inline constexpr bool NEEDS_CALLER<&DetourUnmapMemory2> = true;

std::vector<Hook> GetFeatureExportHooks()
{
   std::vector<Hook> hooks;
   // The loader exports no function of an extension that isn't for presenting
   constexpr auto IsExtension = [](std::string_view name) { return name.ends_with("EXT") || name.ends_with("KHR") || name.ends_with("NV"); };
#define LUMA_EXPORT_HOOK(group, name)                                                                                  \
   if (IsHooked(Function::group, "vk" #name, CommandEvent<&DeviceFunctions::name>::IsNeeded()) && !IsExtension(#name)) \
      hooks.push_back(DeviceExportHook<&Detour##name>("vk" #name));
   LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_EXPORT_HOOK)
#undef LUMA_EXPORT_HOOK
   if (Vk::Splits::IsEnabled())
      hooks.append_range(GetSplitExportHooks());
   return hooks;
}

void ReportUnfollowed(std::string_view name)
{
   if (Vk::Splits::IsEnabled() && !LookupFeatureDetour(name))
      RememberUnknownCommand(name);
#if DEVELOPMENT
   if (feature_functions.none())
      return;
   constexpr std::array UNFOLLOWED = std::to_array<std::string_view>({"vkCmdTraceRaysNV", "vkCmdDispatchGraphAMDX", "vkCmdDispatchGraphIndirectAMDX", "vkCmdDispatchGraphIndirectCountAMDX", "vkCmdCopyMemoryKHR", "vkCmdCopyMemoryToImageKHR", "vkCmdCopyImageToMemoryKHR", "vkCmdCopyMemoryIndirectKHR", "vkCmdCopyMemoryToImageIndirectKHR"});
   if (!std::ranges::contains(UNFOLLOWED, name))
      return;
   static std::mutex mutex;
   static std::unordered_set<std::string> reported;
   std::scoped_lock lock(mutex);
   if (reported.emplace(name).second)
      Log::Info("Vulkan: the game loaded {}, which the trace doesn't follow yet: what it does with it isn't captured", name);
#else
   (void)name;
#endif
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
