#include "Handlers/Vulkan/VulkanStateHandlers.hpp"

#include <algorithm>
#include <array>
#include <utility>

#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace {
// The recorded state, null when the command buffer isn't followed. A dynamic state (`part` of it) is kept to be set again after a pass of Luma's:
// `make_replay` gives the Vk::Replay that does it, with copies of what the arguments point to.
template <typename MakeReplay>
Vk::CommandBuffer::State* KeepReplay(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkDynamicState dynamic, uint64_t part, MakeReplay&& make_replay)
{
   Vk::CommandBuffer* const recorded = dispatch.objects ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   if (!recorded)
      return nullptr;
   if (dispatch.objects->restores)
      Vk::SetDynamicState(recorded->state, dynamic, part, make_replay());
   return &recorded->state;
}

// The same with the function's arguments, for one without pointers
template <auto FUNCTION, typename... Values>
Vk::CommandBuffer::State* KeepState(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkDynamicState dynamic, uint64_t part, Values... values)
{
   return KeepReplay(dispatch, command_buffer, dynamic, part, [&] { return [=](const DeviceFunctions& functions, VkCommandBuffer cb) { (functions.*FUNCTION)(cb, values...); }; });
}
} // namespace

void PreCmdSetBlendConstants(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const float* constants)
{
   RunEvent<&DeviceFunctions::CmdSetBlendConstants>(dispatch, command_buffer, constants);
   Vk::CommandBuffer::State* const state = KeepReplay(dispatch, command_buffer, VK_DYNAMIC_STATE_BLEND_CONSTANTS, 0, [&] {
      return [values = std::array{constants[0], constants[1], constants[2], constants[3]}](const DeviceFunctions& functions, VkCommandBuffer cb) { functions.CmdSetBlendConstants(cb, values.data()); };
   });
   if (state)
      std::copy_n(constants, 4, state->blend_constants.begin());
}

void PreCmdSetDepthTestEnable(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBool32 enable)
{
   RunEvent<&DeviceFunctions::CmdSetDepthTestEnable>(dispatch, command_buffer, enable);
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetDepthTestEnable>(dispatch, command_buffer, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, 0, enable))
      state->fixed.depth_stencil.depthTestEnable = enable;
}

void PreCmdSetCullMode(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCullModeFlags mode)
{
   if (Vk::CommandBuffer::State* const state = KeepState<&DeviceFunctions::CmdSetCullMode>(dispatch, command_buffer, VK_DYNAMIC_STATE_CULL_MODE, 0, mode))
      state->fixed.rasterization.cullMode = mode;
}

void PreCmdSetLineWidth(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, float width)
{
   KeepState<&DeviceFunctions::CmdSetLineWidth>(dispatch, command_buffer, VK_DYNAMIC_STATE_LINE_WIDTH, 0, width);
}
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
