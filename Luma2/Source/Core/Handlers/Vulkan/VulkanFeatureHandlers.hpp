#pragma once

#include <string_view>

#include "Game/Vulkan/VulkanCommandEvents.hpp"
#include "Hooks/HookFunctions.hpp"

namespace Luma {
namespace Handlers {
namespace Vulkan {
template <auto FUNCTION>
bool HasEvents()
{
   return Game::CommandEvents::Vulkan::CommandEvent<FUNCTION>::IsNeeded();
}

// `name` is as in LUMA_VULKAN_HOOKED_FUNCTIONS, `requested` what the features and the game's module ask for.
// Always hooked: functions with events, the queues' and, while command buffers are split, all commands.
// Of the requested groups: what a feature that is on needs, and the rest only with Tracking::Vulkan::IsNeeded
// (copies and clears then only in Development builds, for the trace).
bool IsHooked(Hooks::Vulkan::Function function, std::string_view name, bool has_events, const Hooks::Vulkan::Functions& requested);
bool UsesFrameGeneration();
// The report of a lost device: what it reads, and the calls that can tell of one
bool ReportsLostDevice();
bool SplitsCommandBuffers();
// Logs once each function the trace should follow but Luma has no detour of
void ReportUntraced(std::string_view name);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
