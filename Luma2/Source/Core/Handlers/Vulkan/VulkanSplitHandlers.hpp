#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"

// Of VulkanSplitHooks.cpp: the commands of a game's command buffer that is split (Tracking::Vulkan::Splits)

namespace Luma {
namespace Handlers {
namespace Vulkan {
namespace Splits = Tracking::Vulkan::Splits;
namespace Vk = Tracking::Vulkan;
using Hooks::Vulkan::DeviceDispatch;
using Hooks::Vulkan::DeviceFunctions;
using Hooks::Vulkan::SplitFunctions;

// The ones that set what no part can be given again, by name. Empty for the others.
template <auto Member>
inline constexpr std::string_view UNFOLLOWED_STATE = {};
#define LUMA_NAME_State(name) \
   template <>                \
   inline constexpr std::string_view UNFOLLOWED_STATE<&SplitFunctions::name> = "vk" #name;
#define LUMA_NAME_Other(name)
#define LUMA_NAME_STATE(kind, name) LUMA_NAME_##kind(name)
LUMA_VULKAN_SPLIT_FUNCTIONS(LUMA_NAME_STATE)
#undef LUMA_NAME_STATE
#undef LUMA_NAME_Other
#undef LUMA_NAME_State

// What a command binds that Vk::Restore doesn't bind again: nothing but for the ones below
template <auto Member>
struct Followed
{
   static void Follow(Vk::SplitInputs&, const auto&...) {}
};

inline void SetSlots(std::vector<std::optional<Vk::VertexBuffer>>& slots, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes)
{
   if (slots.size() < first + count)
      slots.resize(first + count);
   for (uint32_t i = 0; i < count; i++)
      slots[first + i] = {.buffer = buffers[i], .offset = offsets[i], .size = sizes ? std::optional(sizes[i]) : std::nullopt};
}

template <>
struct Followed<&DeviceFunctions::CmdBindIndexBuffer>
{
   static void Follow(Vk::SplitInputs& inputs, VkBuffer buffer, VkDeviceSize offset, VkIndexType type) { inputs.index_buffer = {buffer, offset, std::nullopt, type}; }
};

template <>
struct Followed<&DeviceFunctions::CmdBindIndexBuffer2>
{
   static void Follow(Vk::SplitInputs& inputs, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, VkIndexType type) { inputs.index_buffer = {buffer, offset, size, type}; }
};

template <>
struct Followed<&DeviceFunctions::CmdBindVertexBuffers>
{
   static void Follow(Vk::SplitInputs& inputs, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets)
   {
      SetSlots(inputs.vertex_buffers, first, count, buffers, offsets, nullptr);
   }
};

template <>
struct Followed<&DeviceFunctions::CmdBindVertexBuffers2>
{
   static void Follow(Vk::SplitInputs& inputs, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize*)
   {
      SetSlots(inputs.vertex_buffers, first, count, buffers, offsets, sizes);
   }
};

template <>
struct Followed<&SplitFunctions::CmdBindTransformFeedbackBuffersEXT>
{
   static void Follow(Vk::SplitInputs& inputs, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes)
   {
      SetSlots(inputs.feedback_buffers, first, count, buffers, offsets, sizes);
   }
};

// What was bound before is undefined after
template <>
struct Followed<&DeviceFunctions::CmdExecuteCommands>
{
   static void Follow(Vk::SplitInputs& inputs, uint32_t, const VkCommandBuffer*)
   {
      inputs.index_buffer.reset();
      inputs.vertex_buffers.clear();
      inputs.feedback_buffers.clear();
   }
};

// Ray tracing's descriptors and pipelines aren't followed
void FollowBindPoint(const DeviceDispatch& dispatch, Vk::SplitInputs& inputs, const auto& argument)
{
   using Argument = std::remove_cvref_t<decltype(argument)>;
   bool is_other = false;
   if constexpr (std::is_same_v<Argument, VkPipelineBindPoint>)
      is_other = argument > VK_PIPELINE_BIND_POINT_COMPUTE;
   else if constexpr (requires { argument->stageFlags; argument->layout; } && !std::is_same_v<Argument, const VkPushConstantsInfoKHR*>)
      is_other = Vk::HasRayStages(dispatch, argument->stageFlags);
   if (is_other)
      inputs.unfollowed = Vk::RAY_TRACING_COMMAND;
}

// The device's `Member` on the part that the command buffer goes on in. Only with DeviceDispatch::splits.
template <auto Member, typename... Arguments>
auto RecordOnPart(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, Arguments... arguments)
{
   const Splits::DeviceState& state = *dispatch.splits;
   const auto function = [&] {
      if constexpr (requires(const SplitFunctions& functions) { functions.*Member; })
         return state.others.*Member;
      else
         return state.driver.*Member;
   }();
   // Of an argument too: vkCmdPreprocessGeneratedCommandsEXT has another command buffer
   const auto redirect = [&]<typename Argument>(const Argument& argument) {
      if constexpr (std::is_same_v<Argument, VkCommandBuffer>)
      {
         const Vk::CommandBuffer* other = Vk::FindCommandBuffer(dispatch, argument);
         return other ? Splits::GetRecorded(*other) : argument;
      }
      else
         return argument;
   };
   Vk::CommandBuffer* recorded = Vk::FindCommandBuffer(dispatch, command_buffer);
   if (!recorded)
      return function(command_buffer, redirect(arguments)...);
   Vk::SplitInputs& inputs = recorded->state.split_inputs;
   (FollowBindPoint(dispatch, inputs, arguments), ...);
   Followed<Member>::Follow(inputs, arguments...);
   if constexpr (!UNFOLLOWED_STATE<Member>.empty())
      inputs.unfollowed = UNFOLLOWED_STATE<Member>;
   const VkCommandBuffer target = Splits::GetRecorded(*recorded);
   if constexpr (sizeof...(Arguments) == 0 && std::is_same_v<decltype(function(command_buffer, arguments...)), VkResult>) // vkEndCommandBuffer
   {
      const VkResult ended = recorded->parts ? recorded->parts->result : VK_SUCCESS;
      const VkResult result = function(target);
      return ended != VK_SUCCESS ? ended : result;
   }
   else
      return function(target, redirect(arguments)...);
}

// The first of `names` that the device has, empty without any
std::string FindUnknownCommand(const DeviceDispatch& dispatch, std::span<const std::string> names);
} // namespace Vulkan
} // namespace Handlers
} // namespace Luma
