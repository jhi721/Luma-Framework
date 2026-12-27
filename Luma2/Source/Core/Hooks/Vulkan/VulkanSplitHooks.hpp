#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "Hooks/HookManager.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

// Core names a split command buffer by the game's handle: every vkCmd* in DeviceDispatch::functions records on the part
namespace Luma {
namespace Hooks {
namespace Vulkan {
void LoadSplitFunctions(const DeviceDispatch& dispatch, SplitFunctions& functions);
void RedirectCommands(DeviceFunctions& functions);

// The detours of SplitFunctions, null for another function
PFN_vkVoidFunction LookupSplitDetour(std::string_view name);
std::vector<Hook> GetSplitExportHooks();
void RememberUnknownCommand(std::string_view name);
// The ones from `first` on, in the order they came in
std::vector<std::string> GetUnknownCommands(size_t first);
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
