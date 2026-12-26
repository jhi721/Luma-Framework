#pragma once

#include <memory>
#include <optional>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanFirstUses.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanRequest.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Effects {
namespace SR {
namespace Vulkan {
namespace XeSS {
struct Library;
struct Context;

struct State
{
   Capabilities capabilities;
   SettingsData settings;
   VkDevice device = VK_NULL_HANDLE;
   std::shared_ptr<const Library> library; // Its contexts keep it loaded
   std::shared_ptr<Context> context; // The draw's, also held by the command buffers that use it
   FirstUses<Context> contexts;
   std::optional<Refusal> refusal; // Why the last draw failed
};

bool Init(State& state, VkDevice device);
void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, VkCommandBuffer command_buffer, const SettingsData& settings);
bool Evaluate(State& state, VkCommandBuffer command_buffer, const DrawInputs<Resources::Database::Vulkan::Image>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, VkCommandBuffer_T, Resources::Database::Vulkan::Image>);
} // namespace XeSS
} // namespace Vulkan
} // namespace SR
} // namespace Effects
} // namespace Luma
