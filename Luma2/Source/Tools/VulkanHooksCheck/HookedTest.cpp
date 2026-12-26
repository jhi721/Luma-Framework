// Which of Vulkan's functions the features have hooked (Handlers::Vulkan::IsHooked), without a device: the features' answers are the test's.
// Exit code: the failures.

#include <algorithm>
#include <cstdio>
#include <initializer_list>
#include <set>
#include <string>
#include <string_view>

#include "Handlers/Vulkan/VulkanFeatureHandlers.cpp"

using namespace Luma;
using Hooks::Vulkan::Function;
using Names = std::set<std::string_view>;

namespace {
Game::Vulkan::Events events;
Resources::Bindings::Options bindings;
bool draws = false, tracked = false, splits = false, upgrades = false, moves = false;
int failures = 0;
} // namespace

void Log::Write(Level, std::string_view) {}

const Game::Vulkan::Events& Game::Registry::GetVulkanEvents()
{
   return events;
}

bool Game::Registry::HasVulkanDrawCallbacks()
{
   return draws;
}

const Resources::Bindings::Options& Resources::Bindings::GetOptions()
{
   return bindings;
}

bool Resources::Mirrors::IsNeeded()
{
   return upgrades;
}

bool Tracking::Vulkan::IsNeeded()
{
   return tracked;
}

bool Tracking::Vulkan::Splits::IsEnabled()
{
   return splits;
}

bool Effects::MotionVectors::Vulkan::IsConfigured()
{
   return moves;
}

bool Validation::WantsDred()
{
   return false;
}

bool Effects::FG::IsNeeded()
{
   return false;
}

namespace {
struct Hooked
{
   Function function;
   std::string_view name;
   bool (*has_events)();
};

constexpr Hooked FUNCTIONS[] = {
#define LUMA_HOOKED(group, name) {Function::group, "vk" #name, &Handlers::Vulkan::HasEvents<&Hooks::Vulkan::DeviceFunctions::name>},
   LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_HOOKED)
#undef LUMA_HOOKED
};

Names Select(auto&& is_wanted)
{
   Names names;
   for (const Hooked& hooked : FUNCTIONS)
   {
      if (is_wanted(hooked))
         names.insert(hooked.name);
   }
   return names;
}

Names GetHooked(const Hooks::Vulkan::Functions& requested)
{
   return Select([&](const Hooked& hooked) { return Handlers::Vulkan::IsHooked(hooked.function, hooked.name, hooked.has_events(), requested); });
}

Names GetGroups(std::initializer_list<Function> groups)
{
   return Select([&](const Hooked& hooked) { return std::ranges::contains(groups, hooked.function); });
}

Names operator+(Names names, const Names& others)
{
   names.insert(others.begin(), others.end());
   return names;
}

Names operator-(Names names, const Names& others)
{
   std::erase_if(names, [&](std::string_view name) { return others.contains(name); });
   return names;
}

Names operator&(Names names, const Names& others)
{
   std::erase_if(names, [&](std::string_view name) { return !others.contains(name); });
   return names;
}

void Check(const char* what, const Names& hooked, const Names& expected)
{
   const Names missing = expected - hooked, extra = hooked - expected;
   std::printf("  %s %s\n", missing.empty() && extra.empty() ? "ok  " : "FAIL", what);
   for (const std::string_view name : missing)
      std::printf("       not hooked: %s\n", name.data());
   for (const std::string_view name : extra)
      std::printf("       hooked: %s\n", name.data());
   failures += missing.empty() && extra.empty() ? 0 : 1;
}
} // namespace

int main()
{
   const Hooks::Vulkan::Functions none, all = Hooks::Vulkan::Functions().set();
   const Names queues = {"vkQueueSubmit", "vkQueueBindSparse", "vkQueueWaitIdle", "vkQueueSubmit2"};
   const Names everything = Select([](const Hooked&) { return true; });
   const Names draw_or_dispatch = GetGroups({Function::Draw, Function::Dispatch});
   const Names vertex_buffers = {"vkCmdBindVertexBuffers"}, bound_buffers = {"vkCmdBindVertexBuffers", "vkCmdBindIndexBuffer", "vkCmdBindIndexBuffer2"};

   Check("nothing asked for: the queues alone", GetHooked(none), queues);

   events.on_begin_render_pass = [](auto...) {};
   Check("an event: every function that runs it", GetHooked(none), queues + Names{"vkCmdBeginRenderPass", "vkCmdBeginRenderPass2"});
   events = {};
   events.on_create_sampler = [](auto...) {};
   Check("an event of the device's functions", GetHooked(none), queues + Names{"vkCreateSampler", "vkWriteSamplerDescriptorsEXT"});
   events = {};
   events.on_bind_index_buffer = [](auto...) {};
   Check("an event of what only events need", GetHooked(none), queues + Names{"vkCmdBindIndexBuffer", "vkCmdBindIndexBuffer2"});
   events = {};

   splits = true;
   Check("split command buffers: every command", GetHooked(none), queues + GetGroups({Function::CommandBuffer}) + Select([](const Hooked& hooked) { return hooked.name.starts_with("vkCmd"); }));
   splits = false;

   const Names draws_alone = GetHooked(Hooks::Vulkan::Functions().set(size_t(Function::Draw)));
   Check("one group: nothing of another", draws_alone, queues + GetGroups({Function::Draw}));

   // The replaced shaders
   const Names replaced = GetHooked(all);
   Check("replaced shaders: draws, dispatches and shaders, not images, memory or what is copied",
      replaced & (draw_or_dispatch + GetGroups({Function::Resource, Function::Memory, Function::Copy, Function::Clear})), draw_or_dispatch);
   Check("replaced shaders: with their pipelines and sets", Names{"vkCreateShaderModule", "vkCreateGraphicsPipelines", "vkCmdBindPipeline", "vkCmdBindDescriptorSets", "vkDestroyShaderEXT"} - replaced, {});
   Check("replaced shaders: not the vertex and index buffers", bound_buffers - replaced, bound_buffers);
   draws = true;
   Check("passes among the game's: the vertex buffers too", GetHooked(all) - replaced, vertex_buffers);
   draws = false;

   upgrades = true;
   const Names upgraded = GetHooked(all) - replaced;
   Check("texture upgrades: images, passes and their copies", Names{"vkCreateImage", "vkCreateFramebuffer", "vkCmdBeginRendering", "vkCmdCopyImage", "vkCmdClearColorImage"} - upgraded, {});
   Check("texture upgrades: no buffers", Names{"vkCreateBuffer", "vkCmdCopyBuffer", "vkCmdCopyBuffer2", "vkCmdUpdateBuffer", "vkCmdFillBuffer"} - upgraded,
      {"vkCreateBuffer", "vkCmdCopyBuffer", "vkCmdCopyBuffer2", "vkCmdUpdateBuffer", "vkCmdFillBuffer"});
   upgrades = false;

#if DEVELOPMENT
   tracked = true;
   Check("Development: all but the vertex and index buffers with what the game binds", GetHooked(all), everything - bound_buffers);
   moves = true;
   Check("Development: all with motion vectors too", GetHooked(all), everything);
#else
   const Names buffer_copies = {"vkCmdCopyBuffer", "vkCmdCopyBuffer2", "vkCmdUpdateBuffer"};
   moves = true;
   Check("motion vectors: the vertex and index buffers and what writes them", GetHooked(all) - replaced, bound_buffers + buffer_copies);
   moves = false;
   bindings.track_uploads = true;
   Check("followed uploads: the copies from and to buffers", GetHooked(all) - replaced, buffer_copies + Names{"vkCmdCopyImageToBuffer", "vkCmdCopyImageToBuffer2"});
   bindings.track_uploads = false;
   tracked = true;
   Check("what the game binds: no allocations, copies or clears but for the fills", GetHooked(all),
      everything - bound_buffers - Names{"vkAllocateMemory"} - (GetGroups({Function::Copy, Function::Clear}) - Names{"vkCmdFillBuffer"}));
#endif

   std::printf("  %d failures\n", failures);
   return failures;
}
