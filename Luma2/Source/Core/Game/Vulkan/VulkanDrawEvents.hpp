#pragma once

#include <algorithm>
#include <functional>

#include "Game/Game.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

namespace Luma {
namespace Game {
namespace DrawEvents {
namespace Vulkan {
inline Game::Vulkan::DrawCall GetDraw(const Tracking::Vulkan::Call& call)
{
   return {.indexed = call.indexed,
      .indirect = call.indirect,
      .vertex_or_index_count = call.count,
      .instance_count = call.instances,
      .start_vertex_or_index = call.first,
      .base_vertex = call.base_vertex,
      .start_instance = call.first_instance,
      .mesh_groups = call.groups,
      .draw_count = call.indirect ? 0 : std::max(call.draws, 1u)};
}

// Runs a draw or a dispatch of the game's: its events before it (variant first, then the first hash callback in D3D12's stage order, else the
// generic one), then the call unless they skipped or replaced it, with Luma's textures bound for its replaced shaders. A render pass a
// callback left is resumed before the call. None when the call ran as the game made it.
DrawResult Run(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Tracking::Vulkan::Call& call, const std::function<void()>& original);
} // namespace Vulkan
} // namespace DrawEvents
} // namespace Game
} // namespace Luma
