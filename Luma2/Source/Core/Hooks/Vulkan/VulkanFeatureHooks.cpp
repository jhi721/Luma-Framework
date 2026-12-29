#include "Hooks/Vulkan/VulkanFeatureHooks.hpp"

#include <algorithm>
#include <array>
#include <vector>

#include "Handlers/Vulkan/VulkanFeatureHandlers.hpp"
#include "Hooks/Vulkan/VulkanAddressExtension.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Hooks/Vulkan/VulkanSplitHooks.hpp"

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
      bool (*has_events)();
      PFN_vkVoidFunction detour;
   };

#define LUMA_DETOUR_ENTRY(group, name) Entry{Function::group, "vk" #name, &Handlers::Vulkan::HasEvents<&DeviceFunctions::name>, reinterpret_cast<PFN_vkVoidFunction>(&Detour##name)},
   static const std::array ENTRIES = {LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_DETOUR_ENTRY)};
#undef LUMA_DETOUR_ENTRY
   auto entry = std::ranges::find(ENTRIES, name, &Entry::name);
   for (const std::string_view suffix : {"KHR", "EXT", "AMD"})
   {
      if (entry == ENTRIES.end() && name.ends_with(suffix))
         entry = std::ranges::find(ENTRIES, name.substr(0, name.size() - suffix.size()), &Entry::name);
   }
   if (entry != ENTRIES.end() && Handlers::Vulkan::IsHooked(entry->function, entry->name, entry->has_events(), feature_functions))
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
   // Of the extensions' functions, the loader only exports those for presenting
   constexpr auto IsExtension = [](std::string_view name) { return name.ends_with("EXT") || name.ends_with("KHR") || name.ends_with("NV"); };
   const auto is_hooked = [replaces_addresses = CanReplaceAddressExtension()](Function function, std::string_view name, bool has_events) {
      return Handlers::Vulkan::IsHooked(function, name, has_events, feature_functions) || (replaces_addresses && LookupAddressDetour(name));
   };
#define LUMA_EXPORT_HOOK(group, name)                                                                                        \
   if (!IsExtension(#name) && is_hooked(Function::group, "vk" #name, Handlers::Vulkan::HasEvents<&DeviceFunctions::name>())) \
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
   if (feature_functions.any())
      Handlers::Vulkan::ReportUntraced(name);
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
