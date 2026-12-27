#pragma once

#include <string_view>

#include "Game/Vulkan/VulkanCommandEvents.hpp"
#include "Hooks/HookFunctions.hpp"

// What the features ask to be hooked

namespace Luma {
namespace Handlers {
namespace Vulkan {
// Whether an event the game's module set runs in the function, a member of DeviceFunctions
template <auto FUNCTION>
bool HasEvents()
{
   return Game::CommandEvents::Vulkan::CommandEvent<FUNCTION>::IsNeeded();
}

// Of LUMA_VULKAN_HOOKED_FUNCTIONS, by its group and its name there, and with its HasEvents. Whatever is `requested`, the groups the features and the game's module ask for: one with
// events, the queues' and, while command buffers are split, all commands. Of these groups: what a feature that is on needs, and the rest only when what the game binds is followed
// (Tracking::Vulkan::IsNeeded), but for copies and clears, which only the trace of Development builds needs then.
bool IsHooked(Hooks::Vulkan::Function function, std::string_view name, bool has_events, const Hooks::Vulkan::Functions& requested);
bool UsesFrameGeneration();
// The report of a lost device: what it reads, and the calls that can tell of one
bool ReportsLostDevice();
// All the commands are hooked then
bool SplitsCommandBuffers();
// The game asked for a function Luma has no detour of: tells once of each that the trace should follow
void ReportUntraced(std::string_view name);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
