// Whether the viewports and scissors a game's module changes in their events reach the driver, Luma's record and what is set again after its passes.
// The detours and the handlers are Core's, what they call is the test's. No GPU or driver. Exit code: the failures.

#include <array>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Game/Vulkan/VulkanCommandEvents.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

using namespace Luma;
using namespace Luma::Hooks::Vulkan;

namespace {
Game::Vulkan::Events events;
DeviceDispatch device;
Tracking::Vulkan::CommandBuffer recorded;
std::vector<std::string> calls; // The driver's
int scope_depth = 0;
int failures = 0;
const VkCommandBuffer command_buffer = VkCommandBuffer(uintptr_t(1));

void Expect(const std::string& what, bool right)
{
   if (right)
      return;
   failures++;
   printf("  FAIL %s\n", what.c_str());
}

float GetWidth(const VkViewport& viewport) { return viewport.width; }

float GetWidth(const VkRect2D& scissor) { return float(scissor.extent.width); }

template <typename Rect>
std::string List(const Rect* rects, size_t count)
{
   std::string list;
   for (size_t i = 0; i < count; i++)
      list += std::format(" {}", GetWidth(rects[i]));
   return list;
}

template <typename Rect>
void VKAPI_CALL SetInDriver(VkCommandBuffer, uint32_t first, uint32_t count, const Rect* rects)
{
   calls.push_back(std::format("from {}:{}", first, List(rects, count)));
}

template <typename Rect>
void VKAPI_CALL SetWithCountInDriver(VkCommandBuffer, uint32_t count, const Rect* rects)
{
   calls.push_back(std::format("all:{}", List(rects, count)));
}

// `call` sets those of `game` from 0 on, `wanted` is how the driver's function shows them
template <typename Rect>
void Check(const std::string& name, const std::vector<Rect>& game, const std::vector<Rect> Tracking::Vulkan::CommandBuffer::State::* kept, const std::function<void(const Rect*)>& call, const std::string& prefix)
{
   const std::string own = List(game.data(), game.size());
   std::string changed;
   for (const Rect& rect : game)
      changed += std::format(" {}", GetWidth(rect) + 100.f);
   const auto run = [&](const std::string& how, const std::string& wanted, bool is_followed) {
      calls.clear();
      recorded.state = {};
      device.objects = is_followed ? std::make_shared<Tracking::Vulkan::Objects>() : nullptr;
      if (is_followed)
         device.objects->restores = true;
      call(game.data());
      const std::string what = std::format("{} of {}, {}", name, game.size(), how);
      Expect(what + ": the driver's", calls == std::vector{prefix + wanted});
      Expect(what + ": the game's own are changed", List(game.data(), game.size()) == own);
      const std::vector<Rect>& state = recorded.state.*kept;
      Expect(what + ": the recorded ones", List(state.data(), state.size()) == (is_followed ? wanted : ""));
      Expect(what + ": kept to be set again", recorded.state.dynamic.size() == size_t(is_followed));
      calls.clear();
      for (const Tracking::Vulkan::DynamicState& dynamic : recorded.state.dynamic)
         dynamic.replay(device.functions, command_buffer);
      Expect(what + ": set again", calls == (is_followed ? std::vector{prefix + wanted} : std::vector<std::string>()));
   };

   events = {};
   run("without an event", own, true);
   events.on_set_viewports = [](VkCommandBuffer, uint32_t, std::span<VkViewport> viewports) {
      for (VkViewport& viewport : viewports)
         viewport.width += 100.f;
   };
   events.on_set_scissors = [](VkCommandBuffer, uint32_t, std::span<VkRect2D> scissors) {
      for (VkRect2D& scissor : scissors)
         scissor.extent.width += 100;
   };
   run("changed", changed, true);
   run("changed without a record", changed, false);
   // Luma's own only go to the driver
   Hooks::Scope::Guard scope;
   calls.clear();
   recorded.state = {};
   call(game.data());
   Expect(name + " of Luma's", calls == std::vector{prefix + own} && recorded.state.dynamic.empty());
}
} // namespace

namespace Luma {
const Game::Vulkan::Events& Game::Registry::GetVulkanEvents()
{
   return events;
}

Hooks::Scope::Guard::Guard()
{
   scope_depth++;
}

Hooks::Scope::Guard::~Guard()
{
   scope_depth--;
}

bool Hooks::Scope::IsActive()
{
   return scope_depth != 0;
}

const DeviceDispatch* Hooks::Vulkan::FindDeviceCached(const void*)
{
   return &device;
}

namespace Tracking {
namespace Vulkan {
CommandBuffer* FindCommandBuffer(const DeviceDispatch&, VkCommandBuffer)
{
   return &recorded;
}

void SetDynamicState(CommandBuffer::State& state, VkDynamicState dynamic, uint64_t part, Replay replay)
{
   state.dynamic.push_back({dynamic, part, std::move(replay)});
}

// What the other handlers of the file call
void Resume(const DeviceDispatch&, CommandBuffer&) {}

void SetVertexBuffers(CommandBuffer::State&, uint32_t, std::span<const VkBuffer>, const VkDeviceSize*, const VkDeviceSize*, const VkDeviceSize*) {}

void OnPushConstants(const DeviceDispatch&, VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, std::span<const std::byte>) {}
} // namespace Vulkan
} // namespace Tracking

void Effects::MotionVectors::Vulkan::OnBindVertexBuffers(const DeviceDispatch&, VkCommandBuffer, uint32_t, std::span<const VkBuffer>, const VkDeviceSize*, const VkDeviceSize*, const VkDeviceSize*) {}

void Effects::MotionVectors::Vulkan::OnBindIndexBuffer(const DeviceDispatch&, VkCommandBuffer, VkBuffer, VkDeviceSize, std::optional<VkDeviceSize>, VkIndexType) {}

#if DEVELOPMENT
void Trace::Stats::Vulkan::Add(Counter, uint64_t) {}

void Trace::Readback::Vulkan::ReadDeferred(const DeviceDispatch&, Tracking::Vulkan::CommandBuffer&) {}
#endif
} // namespace Luma

int main()
{
   device.functions.CmdSetViewport = &SetInDriver<VkViewport>;
   device.functions.CmdSetScissor = &SetInDriver<VkRect2D>;
   device.functions.CmdSetViewportWithCount = &SetWithCountInDriver<VkViewport>;
   device.functions.CmdSetScissorWithCount = &SetWithCountInDriver<VkRect2D>;
   // One is kept in another way than more
   for (const uint32_t count : {1u, 2u})
   {
      std::vector<VkViewport> viewports = {{.width = 10.f}, {.width = 20.f}};
      std::vector<VkRect2D> scissors = {{.extent = {30, 1}}, {.extent = {40, 1}}};
      viewports.resize(count);
      scissors.resize(count);
      using State = Tracking::Vulkan::CommandBuffer::State;
      Check<VkViewport>("vkCmdSetViewport", viewports, &State::viewports, [&](const VkViewport* game) { DetourCmdSetViewport(command_buffer, 0, count, game); }, "from 0:");
      Check<VkRect2D>("vkCmdSetScissor", scissors, &State::scissors, [&](const VkRect2D* game) { DetourCmdSetScissor(command_buffer, 0, count, game); }, "from 0:");
      Check<VkViewport>("vkCmdSetViewportWithCount", viewports, &State::viewports, [&](const VkViewport* game) { DetourCmdSetViewportWithCount(command_buffer, count, game); }, "all:");
      Check<VkRect2D>("vkCmdSetScissorWithCount", scissors, &State::scissors, [&](const VkRect2D* game) { DetourCmdSetScissorWithCount(command_buffer, count, game); }, "all:");
   }
   printf(failures ? "%d failures\n" : "The changed viewports and scissors arrive\n", failures);
   return failures;
}
