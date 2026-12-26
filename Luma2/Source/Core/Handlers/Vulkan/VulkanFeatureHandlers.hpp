#pragma once

#include <string_view>

#include "Hooks/HookFunctions.hpp"

// What the features ask to be hooked

namespace Luma {
namespace Handlers {
namespace Vulkan {
// Of LUMA_VULKAN_HOOKED_FUNCTIONS, by its group and its name there. `requested` are the groups the features and the game's module ask for: some of their functions are hooked
// only when what the game binds is followed (Tracking::Vulkan::IsNeeded), and copies and clears then only for the trace.
bool IsHooked(Hooks::Vulkan::Function function, std::string_view name, const Hooks::Vulkan::Functions& requested);
bool UsesFrameGeneration();
// All the commands are hooked then
bool SplitsCommandBuffers();
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
