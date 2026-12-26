#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "Hooks/HookManager.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

// How the commands of a split command buffer get to the part of Luma's (Tracking::Vulkan::Splits). Everything in Core names a command buffer by
// the game's handle, and DeviceDispatch::functions take it there: every vkCmd* in them, whoever calls it, records on the part.
namespace Luma {
namespace Hooks {
namespace Vulkan {
void LoadSplitFunctions(const DeviceDispatch& dispatch, SplitFunctions& functions);
void RedirectCommands(DeviceFunctions& functions);

// The detours of SplitFunctions, null for another function
PFN_vkVoidFunction LookupSplitDetour(std::string_view name);
std::vector<Hook> GetSplitExportHooks();
// The game asked for a function that has no detour
void RememberUnknownCommand(std::string_view name);
// Those from the `first` on, in the order they came in
std::vector<std::string> GetUnknownCommands(size_t first);
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
