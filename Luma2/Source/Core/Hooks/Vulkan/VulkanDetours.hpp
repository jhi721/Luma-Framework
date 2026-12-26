#pragma once

#include <type_traits>

#include "Game/Vulkan/VulkanCommandEvents.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

// What VulkanFeatureHooks.cpp hooks, and what its detours share: VulkanObjectHooks.cpp has those of a device or a queue,
// VulkanCommandHooks.cpp those of a command buffer.

namespace Luma {
namespace Hooks {
namespace Vulkan {
#define LUMA_DECLARE_DETOUR(group, name) std::remove_pointer_t<PFN_vk##name> Detour##name;
LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_DECLARE_DETOUR)
#undef LUMA_DECLARE_DETOUR

namespace HeapTail = Resources::HeapTail::Vulkan;
namespace Readbacks = Resources::CBufferReadback::Vulkan;
namespace Live = Resources::Upgrade::Vulkan::Live;
namespace Scaling = Resources::Scaling::Vulkan;
namespace Upgrades = Resources::Upgrade::Vulkan;
namespace Variants = Shaders::Variants::Vulkan;
namespace Vk = Tracking::Vulkan;
using SamplerPatch = Resources::Samplers::Vulkan::Patch;
using Game::CommandEvents::Vulkan::CommandEvent;
using Game::CommandEvents::Vulkan::Notify;
using Game::CommandEvents::Vulkan::NotifyShader;
using GameEvents = Game::Vulkan::Events;

// The device's, null for one Luma didn't see created (the call can't be passed on then)
struct Context
{
   const DeviceDispatch* dispatch = nullptr;
   bool from_game = false; // Not Luma's own call or a library's
   bool followed = false; // And its objects and command buffers are (Tracking::Vulkan)

   explicit Context(const void* handle)
       : dispatch(FindDeviceCached(handle)), from_game(dispatch && !Scope::IsActive()), followed(from_game && dispatch->objects)
   {
   }

   const DeviceDispatch* operator->() const { return dispatch; }
};

// Of a detour by its handle, which returns the rest when the call can't be passed on
#define LUMA_CONTEXT(handle, ...) \
   const Context context(handle); \
   if (!context.dispatch)         \
      return __VA_ARGS__;

#define LUMA_FOLLOW(...) \
   if (context.followed) \
   {                     \
      __VA_ARGS__;       \
   }

// After an event of a command: what follows is in the pass its callback may have left
template <typename... Arguments>
void ResumePass(const Context& context, VkCommandBuffer command_buffer, const Arguments&...)
{
   Vk::CommandBuffer* recorded = context.followed ? Vk::FindCommandBuffer(*context.dispatch, command_buffer) : nullptr;
   if (!recorded)
      return;
   Scope::Guard scope;
   Vk::Resume(*context.dispatch, *recorded);
}

template <typename... Arguments>
void ResumePass(const Context&, VkDevice, const Arguments&...)
{
}

// The game's events of a command (Game::CommandEvents), which can take its place
#define LUMA_EVENT(name, ...)                                                          \
   if (context.from_game && CommandEvent<&DeviceFunctions::name>::IsNeeded())          \
   {                                                                                   \
      const bool is_replaced = CommandEvent<&DeviceFunctions::name>::Run(__VA_ARGS__); \
      ResumePass(context, __VA_ARGS__);                                                \
      if (is_replaced)                                                                 \
         return;                                                                       \
   }

// The trace is Development builds' only
#if DEVELOPMENT
#define LUMA_TRACE(...) __VA_ARGS__
#define LUMA_COUNT(counter, count) Trace::Stats::Vulkan::Add(Trace::Stats::Vulkan::Counter::counter, count);
// The game's call in the driver, timed for the status
#define LUMA_TIME(kind, ...) Trace::Stats::Vulkan::TimeMemoryCall(context.from_game, Trace::Stats::Vulkan::MemoryCall::kind, [&] { return __VA_ARGS__; })
#else
#define LUMA_TIME(kind, ...) __VA_ARGS__
#define LUMA_TRACE(...)
#define LUMA_COUNT(counter, count)
#endif
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
