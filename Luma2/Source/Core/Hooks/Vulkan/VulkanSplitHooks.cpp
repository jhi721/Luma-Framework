#include "Hooks/Vulkan/VulkanSplitHooks.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <optional>
#include <type_traits>

#include "Hooks/Vulkan/VulkanExportHooks.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"

namespace Luma {
namespace Hooks {
namespace Vulkan {
namespace {
namespace Vk = Tracking::Vulkan;
namespace Splits = Tracking::Vulkan::Splits;

// The ones that set what no part can be given again, by name. Empty for the others.
template <auto Member>
constexpr std::string_view UNFOLLOWED_STATE = {};
#define LUMA_NAME_State(name) \
   template <>                \
   constexpr std::string_view UNFOLLOWED_STATE<&SplitFunctions::name> = "vk" #name;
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

void SetSlots(std::vector<std::optional<Vk::VertexBuffer>>& slots, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes)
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
   constexpr VkShaderStageFlags RAY_STAGES = VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR |
      VK_SHADER_STAGE_INTERSECTION_BIT_KHR | VK_SHADER_STAGE_CALLABLE_BIT_KHR;
   bool is_other = false;
   if constexpr (std::is_same_v<Argument, VkPipelineBindPoint>)
      is_other = argument > VK_PIPELINE_BIND_POINT_COMPUTE;
   // VK_SHADER_STAGE_ALL has them on a device without ray tracing too
   else if constexpr (requires { argument->stageFlags; argument->layout; } && !std::is_same_v<Argument, const VkPushConstantsInfoKHR*>)
      is_other = (argument->stageFlags & RAY_STAGES) && std::ranges::contains(dispatch.creation.extensions, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
   if (is_other)
      inputs.unfollowed = "a command for a ray tracing pipeline";
}

// In the place of the device's `Member`, whose first argument is the command buffer
template <auto Member, typename Type = decltype(Member)>
struct Redirected;

template <auto Member, typename Functions, typename Return, typename... Arguments>
struct Redirected<Member, Return (VKAPI_PTR* Functions::*)(VkCommandBuffer, Arguments...)>
{
   static Return VKAPI_CALL Call(VkCommandBuffer command_buffer, Arguments... arguments)
   {
      const DeviceDispatch* dispatch = FindDeviceCached(command_buffer);
      if (!dispatch || !dispatch->splits)
         return Return();
      const Splits::DeviceState& state = *dispatch->splits;
      const auto function = [&] {
         if constexpr (std::is_same_v<Functions, SplitFunctions>)
            return state.others.*Member;
         else
            return state.driver.*Member;
      }();
      // Of an argument too: vkCmdPreprocessGeneratedCommandsEXT has another command buffer
      const auto redirect = [&]<typename Argument>(const Argument& argument) {
         if constexpr (std::is_same_v<Argument, VkCommandBuffer>)
         {
            const Vk::CommandBuffer* other = Vk::FindCommandBuffer(*dispatch, argument);
            return other ? Splits::GetRecorded(*other) : argument;
         }
         else
            return argument;
      };
      Vk::CommandBuffer* recorded = Vk::FindCommandBuffer(*dispatch, command_buffer);
      if (!recorded)
         return function(command_buffer, redirect(arguments)...);
      Vk::SplitInputs& inputs = recorded->state.split_inputs;
      (FollowBindPoint(*dispatch, inputs, arguments), ...);
      Followed<Member>::Follow(inputs, arguments...);
      if constexpr (!UNFOLLOWED_STATE<Member>.empty())
         inputs.unfollowed = UNFOLLOWED_STATE<Member>;
      const VkCommandBuffer target = Splits::GetRecorded(*recorded);
      if constexpr (sizeof...(Arguments) == 0 && std::is_same_v<Return, VkResult>) // vkEndCommandBuffer
      {
         const VkResult ended = recorded->parts ? recorded->parts->result : VK_SUCCESS;
         const VkResult result = function(target);
         return ended != VK_SUCCESS ? ended : result;
      }
      else
         return function(target, redirect(arguments)...);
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

UnknownCommands& GetUnknownCommands()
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
      DeviceExportHook<&Redirected<&SplitFunctions::CmdResetEvent2>::Call>("vkCmdResetEvent2"),
      DeviceExportHook<&Redirected<&SplitFunctions::CmdWriteTimestamp2>::Call>("vkCmdWriteTimestamp2"),
   };
}

void RememberUnknownCommand(std::string_view name)
{
   if (!name.starts_with("vkCmd"))
      return;
   UnknownCommands& unknown = GetUnknownCommands();
   std::scoped_lock lock(unknown.mutex);
   if (!std::ranges::contains(unknown.names, name))
      unknown.names.emplace_back(name);
}

std::string FindUnknownCommand(const DeviceDispatch& dispatch)
{
   Splits::DeviceState& state = *dispatch.splits;
   UnknownCommands& unknown = GetUnknownCommands();
   std::scoped_lock lock(state.mutex, unknown.mutex);
   for (; state.unknown.empty() && state.checked < unknown.names.size(); state.checked++)
   {
      if (dispatch.get_device_proc_addr(dispatch.device, unknown.names[state.checked].c_str()))
         state.unknown = unknown.names[state.checked];
   }
   return state.unknown;
}
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
