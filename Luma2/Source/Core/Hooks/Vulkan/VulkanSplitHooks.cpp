#include "Hooks/Vulkan/VulkanSplitHooks.hpp"

#include <algorithm>
#include <array>
#include <mutex>

#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Tracking/Vulkan/VulkanSplitCommands.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
// In the place of the device's `Member`, whose first argument is the command buffer
template <auto Member, typename Type = decltype(Member)>
struct Redirected;

template <auto Member, typename Functions, typename Return, typename... Arguments>
struct Redirected<Member, Return (VKAPI_PTR* Functions::*)(VkCommandBuffer, Arguments...)>
{
   static Return VKAPI_CALL Call(VkCommandBuffer command_buffer, Arguments... arguments)
   {
      const auto [dispatch, recorded] = Tracking::Vulkan::FindCommandBuffer(command_buffer);
      if (!dispatch || !dispatch->splits)
         return Return();
      return Tracking::Vulkan::Splits::RecordOnPart<Member>(*dispatch, command_buffer, recorded, arguments...);
   }
};

template <auto Member>
void Redirect(DeviceFunctions& functions)
{
   if constexpr (requires { &Redirected<Member>::Call; })
   {
      if (functions.*Member)
         functions.*Member = &Redirected<Member>::Call;
   }
}

struct UnknownCommands
{
   std::mutex mutex;
   std::vector<std::string> names; // Only added to
};

UnknownCommands& GetUnknown()
{
   static UnknownCommands unknown;
   return unknown;
}
} // namespace

void LoadSplitFunctions(const DeviceDispatch& dispatch, SplitFunctions& functions)
{
   const auto load = [&]<typename Function>(Function& function, const std::string& name) {
      for (const char* suffix : {"", "KHR", "EXT"})
      {
         if (!function)
            function = reinterpret_cast<Function>(dispatch.get_device_proc_addr(dispatch.device, (name + suffix).c_str()));
      }
   };
#define LUMA_LOAD(kind, name) load(functions.name, "vk" #name);
   LUMA_VULKAN_SPLIT_FUNCTIONS(LUMA_LOAD)
#undef LUMA_LOAD
}

void RedirectCommands(DeviceFunctions& functions)
{
   // The game's own, which ends the parts
   const PFN_vkBeginCommandBuffer begin = functions.BeginCommandBuffer;
   const PFN_vkResetCommandBuffer reset = functions.ResetCommandBuffer;
#define LUMA_REDIRECT_OWN(name) Redirect<&DeviceFunctions::name>(functions);
#define LUMA_REDIRECT_HOOKED(group, name) LUMA_REDIRECT_OWN(name)
   LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_REDIRECT_HOOKED)
   LUMA_VULKAN_OWN_FUNCTIONS(LUMA_REDIRECT_OWN)
#undef LUMA_REDIRECT_HOOKED
#undef LUMA_REDIRECT_OWN
   functions.BeginCommandBuffer = begin;
   functions.ResetCommandBuffer = reset;
}

PFN_vkVoidFunction LookupSplitDetour(std::string_view name)
{
   struct Entry
   {
      std::string_view name;
      PFN_vkVoidFunction detour;
   };

#define LUMA_SPLIT_ENTRY(kind, name) Entry{"vk" #name, reinterpret_cast<PFN_vkVoidFunction>(&Redirected<&SplitFunctions::name>::Call)},
   static const std::array ENTRIES = {LUMA_VULKAN_SPLIT_FUNCTIONS(LUMA_SPLIT_ENTRY)};
#undef LUMA_SPLIT_ENTRY
   auto entry = std::ranges::find(ENTRIES, name, &Entry::name);
   for (const std::string_view suffix : {"KHR", "EXT"})
   {
      if (entry == ENTRIES.end() && name.ends_with(suffix))
         entry = std::ranges::find(ENTRIES, name.substr(0, name.size() - suffix.size()), &Entry::name);
   }
   return entry != ENTRIES.end() ? entry->detour : nullptr;
}

std::vector<Hook> GetSplitExportHooks()
{
   // What the loader exports of them: Vulkan's own
   return {
      DeviceExportHook<&Redirected<&SplitFunctions::CmdSetEvent>::Call>("vkCmdSetEvent"),
      DeviceExportHook<&Redirected<&SplitFunctions::CmdResetEvent>::Call>("vkCmdResetEvent"),
      DeviceExportHook<&Redirected<&SplitFunctions::CmdResetQueryPool>::Call>("vkCmdResetQueryPool"),
      DeviceExportHook<&Redirected<&SplitFunctions::CmdWriteTimestamp>::Call>("vkCmdWriteTimestamp"),
      DeviceExportHook<&Redirected<&SplitFunctions::CmdCopyQueryPoolResults>::Call>("vkCmdCopyQueryPoolResults"),
      DeviceExportHook<&Redirected<&SplitFunctions::CmdSetDeviceMask>::Call>("vkCmdSetDeviceMask"),
      DeviceExportHook<&Redirected<&SplitFunctions::CmdSetLineStipple>::Call>("vkCmdSetLineStipple"),
      DeviceExportHook<&Redirected<&SplitFunctions::CmdResetEvent2>::Call>("vkCmdResetEvent2"),
      DeviceExportHook<&Redirected<&SplitFunctions::CmdWriteTimestamp2>::Call>("vkCmdWriteTimestamp2"),
   };
}

void RememberUnknownCommand(std::string_view name)
{
   if (!name.starts_with("vkCmd"))
      return;
   UnknownCommands& unknown = GetUnknown();
   std::scoped_lock lock(unknown.mutex);
   if (!std::ranges::contains(unknown.names, name))
      unknown.names.emplace_back(name);
}

std::vector<std::string> GetUnknownCommands(size_t first)
{
   UnknownCommands& unknown = GetUnknown();
   std::scoped_lock lock(unknown.mutex);
   return {unknown.names.begin() + first, unknown.names.end()};
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
