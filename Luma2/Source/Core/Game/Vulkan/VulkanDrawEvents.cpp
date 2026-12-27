#include "Game/Vulkan/VulkanDrawEvents.hpp"

#include "DeviceData/DeviceData.hpp"
#include "Game/Game.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"

namespace Luma {
namespace Game {
namespace DrawEvents {
namespace Vulkan {
namespace {
using Tracking::Vulkan::CommandBuffer;

Shaders::StageSet GetVariantStages(const CommandBuffer::State& state, bool compute)
{
   Shaders::StageSet stages;
   const Shaders::Variants::Vulkan::Built* variant = state.variants[compute].get();
   for (size_t stage = 0; variant && stage < variant->compiled.size(); stage++)
   {
      if (variant->compiled[stage])
         stages.Set(ShaderStage(stage));
   }
   return stages;
}
} // namespace

DrawResult Run(const Hooks::Vulkan::DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Tracking::Vulkan::Call& call, const std::function<void()>& original)
{
   CommandBuffer* recorded = Tracking::Vulkan::FindCommandBuffer(dispatch, command_buffer);
   const Tracking::Vulkan::Pipeline* pipeline = recorded ? recorded->state.pipelines[call.compute].get() : nullptr;
   if (!pipeline)
   {
      if (recorded)
      {
         Tracking::Vulkan::Resume(dispatch, *recorded);
         Tracking::Vulkan::RestoreClobbered(dispatch, *recorded);
      }
      original();
      return DrawResult::None;
   }
   // The pass and the state that a callback left
   const auto restore = [&] {
      Tracking::Vulkan::Resume(dispatch, *recorded);
      Tracking::Vulkan::RestoreClobbered(dispatch, *recorded);
      Shaders::Variants::Vulkan::BindLuma(dispatch, command_buffer, call.compute); // Also after a callback put the game's shaders back
   };
   // Luma's textures may have been made again since the pipeline was bound
   const std::function<void()> run = [&] {
      restore();
      const bool has_textures = Resources::Database::Vulkan::BindForCall(dispatch, *recorded, call.compute);
      original();
      if (!has_textures)
         Resources::Database::Vulkan::BindVariant(dispatch, *recorded, call.compute);
   };
   if (Registry::GetVulkanEvents().on_draw_while_off && !call.compute && !Settings::IsEnabled())
   {
      Hooks::Scope::Guard scope;
      Registry::GetVulkanEvents().on_draw_while_off(command_buffer);
   }
   const Game::Vulkan::Events& events = Registry::GetVulkanEvents();
   const bool has_events = dispatch.objects->restores &&
      (pipeline->has_callback || events.on_draw_or_dispatch || (events.on_variant_draw && GetVariantStages(recorded->state, call.compute).Any())) && Settings::IsEnabled();
   if (!has_events)
   {
      run();
      return DrawResult::None;
   }

   const Shaders::StageSet stages = call.compute ? Shaders::COMPUTE_STAGES : Shaders::GRAPHICS_STAGES;
   const Game::Vulkan::DrawCall draw = GetDraw(call);
   const Game::Vulkan::DispatchCall dispatched = {.x = call.groups[0], .y = call.groups[1], .z = call.groups[2], .indirect = call.indirect, .base = call.base_groups};
   Game::Vulkan::Call event = {
      .device = dispatch.device,
      .command_buffer = command_buffer,
      .device_data = Devices::Find(dispatch.device),
      .draw = call.compute ? nullptr : &draw,
      .dispatch = call.compute ? &dispatched : nullptr,
      .pipeline = pipeline->handle,
      .variant_stages = GetVariantStages(recorded->state, call.compute),
      .in_render_pass = recorded->state.in_pass,
      .original = &run,
   };
   for (size_t stage = 0; stage < event.hashes.size(); stage++)
   {
      if (stages.Has(ShaderStage(stage)) && pipeline->shaders[stage])
         event.hashes[stage] = pipeline->shaders[stage]->hash;
   }
   DrawResult result = DrawResult::None;
   {
      Hooks::Scope::Guard scope;
      result = Registry::DispatchDrawEvents<Api::Vulkan>(event, pipeline->has_callback ? stages : Shaders::StageSet(), [&] {
         restore(); // The second callback is told the state the first one was
         return GetVariantStages(recorded->state, call.compute);
      });
   }
   if (result == DrawResult::None)
      run();
   Tracking::Vulkan::Resume(dispatch, *recorded);
   Tracking::Vulkan::RestoreClobbered(dispatch, *recorded);
   return result;
}
} // namespace Vulkan
} // namespace DrawEvents
} // namespace Game
} // namespace Luma
