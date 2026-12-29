#pragma once

#include <memory>
#include <optional>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanFirstUses.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanRequest.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

struct NVSDK_NGX_Parameter;

namespace Luma {
namespace Effects {
namespace SR {
namespace Vulkan {
namespace Dlss {
struct Feature;

struct State
{
   Capabilities capabilities;
   RayReconstruction ray_reconstruction; // Whether the device has it
   SettingsData settings; // The feature's
   VkDevice device = VK_NULL_HANDLE;
   NVSDK_NGX_Parameter* capabilities_params = nullptr;
   std::shared_ptr<Feature> feature; // The draw's, also held by the command buffers that use it
   FirstUses<Feature> features;
   std::optional<Refusal> refusal; // Why the last draw failed
};

bool Init(State& state, VkDevice device);
void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, VkCommandBuffer command_buffer, const SettingsData& settings);
bool Evaluate(State& state, VkCommandBuffer command_buffer, const DrawInputs<Resources::Database::Vulkan::Image>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, VkCommandBuffer_T, Resources::Database::Vulkan::Image>);
} // namespace Dlss
} // namespace Vulkan
} // namespace SR
} // namespace Effects
} // namespace Luma
