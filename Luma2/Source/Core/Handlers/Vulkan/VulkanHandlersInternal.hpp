#pragma once

#include <memory>

#include "Game/Vulkan/VulkanCommandEvents.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"

// What the handlers of several areas share, for their .cpp files only

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace Variants = Shaders::Variants::Vulkan;
namespace Vk = Tracking::Vulkan;
using Game::CommandEvents::Vulkan::CommandEvent;
using Game::CommandEvents::Vulkan::Notify;
using GameEvents = Game::Vulkan::Events;
using Hooks::Vulkan::DeviceDispatch;
using Hooks::Vulkan::DeviceFunctions;

// Null when the command buffer isn't followed
inline Vk::CommandBuffer* FindRecorded(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   return dispatch.objects ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
}

// After an event of a command: what follows is in the pass its callback may have left
inline void ResumePass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   Vk::CommandBuffer* const recorded = FindRecorded(dispatch, command_buffer);
   if (!recorded)
      return;
   Hooks::Scope::Guard scope;
   Vk::Resume(dispatch, *recorded);
}

// The game's events of a command (Game::CommandEvents), which can change its arguments. True when one took its place.
template <auto FUNCTION, typename... Arguments>
bool RunEvent(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, Arguments&... arguments)
{
   if (!CommandEvent<FUNCTION>::IsNeeded())
      return false;
   const bool is_replaced = CommandEvent<FUNCTION>::Run(command_buffer, arguments...);
   ResumePass(dispatch, command_buffer);
   return is_replaced;
}

// ---- Of VulkanBindHandlers.cpp, for the draws and the passes too ----

// Whether its module has put the game's shaders back (Variants::UseOriginal)
bool UsesOriginal(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point);
// The game's, as the pass being recorded needs it. `original`: without the replaced shaders.
void BindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipeline pipeline, bool original = false);
// After the game's shader objects of the bind point were bound, or `variant` in their place
void OnBindShaders(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, const std::shared_ptr<const Variants::Built>& variant);
// The pipeline bound before the pass was for other formats than its
void RebindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
