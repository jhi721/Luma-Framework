#include "Hooks/Vulkan/VulkanFeatureHooks.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "Handlers/Vulkan/VulkanFeatureHandlers.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanSplitHooks.hpp"
#include "Log/Log.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
Functions feature_functions;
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
   };

#define LUMA_DETOUR_ENTRY(group, name) Entry{Function::group, "vk" #name, reinterpret_cast<PFN_vkVoidFunction>(&Detour##name)},
   static const std::array ENTRIES = {LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_DETOUR_ENTRY)};
#undef LUMA_DETOUR_ENTRY
   auto entry = std::ranges::find(ENTRIES, name, &Entry::name);
   for (const std::string_view suffix : {"KHR", "EXT", "AMD"})
   {
      if (entry == ENTRIES.end() && name.ends_with(suffix))
         entry = std::ranges::find(ENTRIES, name.substr(0, name.size() - suffix.size()), &Entry::name);
   }
   if (entry != ENTRIES.end() && Handlers::Vulkan::IsHooked(entry->function, entry->name, feature_functions))
      return entry->detour;
   return Handlers::Vulkan::SplitsCommandBuffers() ? LookupSplitDetour(name) : nullptr;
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
#define LUMA_EXPORT_HOOK(group, name)                                                                     \
   if (Handlers::Vulkan::IsHooked(Function::group, "vk" #name, feature_functions) && !IsExtension(#name)) \
      hooks.push_back(DeviceExportHook<&Detour##name>("vk" #name));
   LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_EXPORT_HOOK)
#undef LUMA_EXPORT_HOOK
   if (Handlers::Vulkan::SplitsCommandBuffers())
      hooks.append_range(GetSplitExportHooks());
   return hooks;
}

void ReportUnfollowed(std::string_view name)
{
   if (Handlers::Vulkan::SplitsCommandBuffers() && !LookupFeatureDetour(name))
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
