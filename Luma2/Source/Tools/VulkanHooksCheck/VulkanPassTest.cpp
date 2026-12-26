// What the hooks of render passes and dynamic rendering give the driver, without a device: Hooks/Vulkan/VulkanPassHooks.cpp and its handlers, with
// fakes in place of the features. Each fake tells its name and changes something of its own, so both a lost change and another order show.
// Exit code: the failures.

#include <cstdio>
#include <format>
#include <memory>
#include <string>
#include <string_view>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Handlers/Vulkan/VulkanHandlersInternal.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#if DEVELOPMENT
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

using namespace Luma;
using Hooks::Vulkan::DeviceDispatch;

namespace {
DeviceDispatch device;
Game::Vulkan::Events events;
std::string told;
int depth = 0;
int luma_depth = 0; // Of the calls that are checked: 1 for Luma's own
int failures = 0;
const VkCommandBuffer COMMAND_BUFFER = VkCommandBuffer(uintptr_t(1));
alignas(16) char tracked[16]; // Stands for the objects and the command buffer, which only the fakes get

void Tell(std::string_view what)
{
   told += what;
   told += ' ';
}

template <typename Handle>
Handle Make(uintptr_t value)
{
   return Handle(value);
}

void TellPass(const VkRenderPassBeginInfo& info)
{
   Tell(std::format("driver({} wide, clear {}, framebuffer {}, pass {})", info.renderArea.extent.width, info.pClearValues[0].color.uint32[0], uint64_t(info.framebuffer), uint64_t(info.renderPass)));
}

void TellRendering(const VkRenderingInfo& info)
{
   Tell(std::format("driver({} wide, clear {}, layers {}, mask {})", info.renderArea.extent.width, info.pColorAttachments[0].clearValue.color.uint32[0], info.layerCount, info.viewMask));
}

void Check(std::string_view name, std::string_view wanted)
{
   if (!told.empty())
      told.pop_back();
   if (told != wanted || depth != luma_depth)
   {
      failures++;
      printf("  FAIL %.*s:\n    '%s', not\n    '%.*s'\n", int(name.size()), name.data(), told.c_str(), int(wanted.size()), wanted.data());
   }
   told.clear();
}

void Expect(std::string_view what, bool right)
{
   if (right)
      return;
   failures++;
   printf("  FAIL %.*s\n", int(what.size()), what.data());
}

void SetEvents(bool set)
{
   events = {};
   if (!set)
      return;
   events.on_begin_render_pass = [](VkCommandBuffer, const VkRenderPassBeginInfo&, std::span<VkClearValue> clear_values) {
      Tell("event");
      clear_values[0].color.uint32[0] = 7;
   };
   events.on_begin_rendering = [](VkCommandBuffer, const VkRenderingInfo&, const Game::Vulkan::RenderingAttachments& attachments) {
      Tell("event");
      attachments.colors[0].clearValue.color.uint32[0] = 7;
   };
   events.on_end_pass = [](VkCommandBuffer) { Tell("event"); };
}

void SetDriver()
{
   device.functions.CmdBeginRenderPass = [](VkCommandBuffer, const VkRenderPassBeginInfo* info, VkSubpassContents) { TellPass(*info); };
   device.functions.CmdBeginRenderPass2 = [](VkCommandBuffer, const VkRenderPassBeginInfo* info, const VkSubpassBeginInfo*) { TellPass(*info); };
   device.functions.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo* info) { TellRendering(*info); };
   device.functions.CmdEndRenderPass = [](VkCommandBuffer) { Tell("driver"); };
   device.functions.CmdEndRenderPass2 = [](VkCommandBuffer, const VkSubpassEndInfo*) { Tell("driver"); };
   device.functions.CmdEndRendering = [](VkCommandBuffer) { Tell("driver"); };
   device.functions.CmdEndRendering2 = [](VkCommandBuffer, const VkRenderingEndInfoKHR*) { Tell("driver"); };
}

void CheckCalls(std::string_view what, std::string_view pass, std::string_view rendering, std::string_view end)
{
   using namespace Hooks::Vulkan;
   const auto name = [&](std::string_view function) { return std::format("{}, {}", function, what); };
   const VkClearValue clear = {.color = {.uint32 = {3}}};
   const VkRenderPassBeginInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = Make<VkRenderPass>(1),
      .framebuffer = Make<VkFramebuffer>(1),
      .renderArea = {.extent = {10, 10}},
      .clearValueCount = 1,
      .pClearValues = &clear};
   const VkSubpassBeginInfo subpass = {.sType = VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO};
   DetourCmdBeginRenderPass(COMMAND_BUFFER, &info, VK_SUBPASS_CONTENTS_INLINE);
   Check(name("CmdBeginRenderPass"), pass);
   DetourCmdBeginRenderPass2(COMMAND_BUFFER, &info, &subpass);
   Check(name("CmdBeginRenderPass2"), pass);

   const VkRenderingAttachmentInfo color = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .clearValue = clear};
   const VkRenderingInfo rendering_info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .flags = VK_RENDERING_RESUMING_BIT,
      .renderArea = {.extent = {10, 10}},
      .layerCount = 1,
      .colorAttachmentCount = 1,
      .pColorAttachments = &color};
   DetourCmdBeginRendering(COMMAND_BUFFER, &rendering_info);
   Check(name("CmdBeginRendering"), rendering);
   Expect("the game's own structures", info.renderArea.extent.width == 10 && rendering_info.renderArea.extent.width == 10 && clear.color.uint32[0] == 3 && color.clearValue.color.uint32[0] == 3);

   DetourCmdEndRenderPass(COMMAND_BUFFER);
   Check(name("CmdEndRenderPass"), end);
   const VkSubpassEndInfo end_info = {.sType = VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
   DetourCmdEndRenderPass2(COMMAND_BUFFER, &end_info);
   Check(name("CmdEndRenderPass2"), end);
   DetourCmdEndRendering(COMMAND_BUFFER);
   Check(name("CmdEndRendering"), end);
   DetourCmdEndRendering2(COMMAND_BUFFER, nullptr);
   Check(name("CmdEndRendering2"), end);
}
} // namespace

// ---- The fakes ----

namespace Luma {
const Game::Vulkan::Events& Game::Registry::GetVulkanEvents() { return events; }

const DeviceDispatch* Hooks::Vulkan::FindDeviceCached(const void*) { return &device; }

Hooks::Scope::Guard::Guard() { depth++; }

Hooks::Scope::Guard::~Guard() { depth--; }

bool Hooks::Scope::IsActive() { return depth > 0; }

void Handlers::Vulkan::RebindPipeline(const DeviceDispatch&, VkCommandBuffer) { Tell("rebind"); }

namespace Tracking {
namespace Vulkan {
CommandBuffer* FindCommandBuffer(const DeviceDispatch&, VkCommandBuffer) { return reinterpret_cast<CommandBuffer*>(tracked); }

void Resume(const DeviceDispatch&, CommandBuffer&) { Tell("resume"); }

void OnBeginRenderPass(const DeviceDispatch&, VkCommandBuffer, const VkRenderPassBeginInfo&, VkSubpassContents) { Tell("track"); }

void OnNextSubpass(const DeviceDispatch&, VkCommandBuffer, VkSubpassContents) {}

void OnResumeRendering(const DeviceDispatch&, VkCommandBuffer) { Tell("resuming"); }

void OnBeginRendering(const DeviceDispatch&, VkCommandBuffer, const VkRenderingInfo&) { Tell("track"); }

void OnEndPass(const DeviceDispatch&, VkCommandBuffer) { Tell("track"); }

void FinishPass(const DeviceDispatch&, VkCommandBuffer) { Tell("finish"); }

VkRenderPass GetPassToBegin(const DeviceDispatch&, VkCommandBuffer, VkRenderPass render_pass) { return Make<VkRenderPass>(uintptr_t(render_pass) + 100); }

const VkRenderingInfo* GetRenderingToBegin(const DeviceDispatch&, VkCommandBuffer, const VkRenderingInfo* info)
{
   static VkRenderingInfo split;
   split = *info;
   split.viewMask = 100;
   return &split;
}
} // namespace Vulkan
} // namespace Tracking

namespace Effects {
namespace MotionVectors {
namespace Vulkan {
void OnBeginPass(const DeviceDispatch&, VkCommandBuffer) { Tell("motion"); }

void OnEndPass(const DeviceDispatch&, VkCommandBuffer) { Tell("motion"); }
} // namespace Vulkan
} // namespace MotionVectors
} // namespace Effects

namespace Resources {
void CBufferReadback::Vulkan::OnEndPass(const DeviceDispatch&, VkCommandBuffer) { Tell("readbacks"); }

void Scaling::Vulkan::GrowRenderArea(const DeviceDispatch&, VkRenderPassBeginInfo& info) { info.renderArea.extent.width *= 2; }

void Scaling::Vulkan::GrowRenderArea(const DeviceDispatch&, VkRenderingInfo& info) { info.renderArea.extent.width *= 2; }

namespace Upgrade {
namespace Vulkan {
void BeginRenderPass(const DeviceDispatch&, VkCommandBuffer, VkRenderPassBeginInfo& info)
{
   Tell("upgrades");
   info.renderPass = Make<VkRenderPass>(uintptr_t(info.renderPass) + 10);
}

RenderingRequest::RenderingRequest(const DeviceDispatch&, VkCommandBuffer, const VkRenderingInfo& game)
    : info(game)
{
   Tell("upgrades");
   info.layerCount += 10;
}

void ResolveAfterPass(const DeviceDispatch&, VkCommandBuffer) { Tell("resolve"); }

void EndPass(const DeviceDispatch&, VkCommandBuffer) { Tell("upgrades"); }

// Without a state it leaves the calls as they are
Live::Call::Call(const DeviceDispatch& dispatch, VkCommandBuffer)
    : dispatch(dispatch), state(dispatch.objects ? reinterpret_cast<DeviceState*>(tracked) : nullptr)
{
}

void Live::Call::BeginPass(const VkRenderPassBeginInfo*& info)
{
   if (!state)
      return;
   Tell("live");
   VkRenderPassBeginInfo* const copy = arena.Copy(info, 1);
   copy->framebuffer = Make<VkFramebuffer>(uintptr_t(info->framebuffer) + 1);
   info = copy;
}

void Live::Call::BeginRendering(const VkRenderingInfo*& info)
{
   if (!state)
      return;
   Tell("live");
   VkRenderingInfo* const copy = arena.Copy(info, 1);
   copy->layerCount++;
   info = copy;
}
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources

#if DEVELOPMENT
void Trace::Stats::Vulkan::Add(Counter, uint64_t) {}

bool Trace::DebugDraw::IsActive() { return true; }

void Trace::DebugDraw::Vulkan::CapturePassEnd(const DeviceDispatch&, VkCommandBuffer) { Tell("capture"); }
#endif
} // namespace Luma

int main()
{
   SetDriver();
   for (const bool followed : {true, false})
   {
      // Never owned: nothing looks into it
      device.objects = followed ? std::shared_ptr<Tracking::Vulkan::Objects>(std::shared_ptr<void>(), reinterpret_cast<Tracking::Vulkan::Objects*>(tracked)) : nullptr;
#if DEVELOPMENT
      const std::string_view end = followed ? "driver finish resolve capture motion track readbacks upgrades" : "driver resolve upgrades";
#else
      const std::string_view end = followed ? "driver finish resolve motion track readbacks upgrades" : "driver resolve upgrades";
#endif
      SetEvents(false);
      if (followed)
         CheckCalls("followed", "live upgrades rebind track motion driver(20 wide, clear 3, framebuffer 2, pass 111)",
            "live resuming upgrades rebind track motion driver(20 wide, clear 3, layers 12, mask 100)", end);
      else
         CheckCalls("not followed", "upgrades rebind driver(10 wide, clear 3, framebuffer 1, pass 11)", "upgrades rebind driver(10 wide, clear 3, layers 11, mask 0)", end);
      SetEvents(true);
      const std::string end_with_event = std::format("{} event", end);
      if (followed)
         CheckCalls("followed, with events", "live event resume upgrades rebind track motion driver(20 wide, clear 7, framebuffer 2, pass 111)",
            "live resuming event resume upgrades rebind track motion driver(20 wide, clear 7, layers 12, mask 100)", end_with_event);
      else
         CheckCalls("not followed, with events", "event upgrades rebind driver(10 wide, clear 7, framebuffer 1, pass 11)",
            "event upgrades rebind driver(10 wide, clear 7, layers 11, mask 0)", end_with_event);
      depth = luma_depth = 1;
      CheckCalls("Luma's own", "driver(10 wide, clear 3, framebuffer 1, pass 1)", "driver(10 wide, clear 3, layers 1, mask 0)", "driver");
      depth = luma_depth = 0;
   }
   printf("  %d failures\n", failures);
   return failures;
}
