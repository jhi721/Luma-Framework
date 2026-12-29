#pragma once

#include <array>
#include <cstdint>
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

// Those of plain DLSS, or of Ray Reconstruction
struct FeatureSet
{
   SettingsData settings; // The features'
   FirstUses<Feature> features;
   uint32_t unused_frames = 0; // Of ReleaseUnused
};

struct State
{
   Capabilities capabilities;
   RayReconstruction ray_reconstruction; // Whether the device has it
   SettingsData settings; // The draw's
   VkDevice device = VK_NULL_HANDLE;
   NVSDK_NGX_Parameter* capabilities_params = nullptr;
   std::shared_ptr<Feature> feature; // The draw's, also held by the command buffers that use it
   std::array<FeatureSet, 2> feature_sets; // By SettingsData::ray_reconstruction: a game may lack the guides in any frame, and has both then
   bool evaluated_ray_reconstruction = false; // By the last evaluation: the other set's history is older
   std::optional<Refusal> refusal; // Why the last draw failed
};

bool Init(State& state, VkDevice device);
void Deinit(State& state);
void ReleaseResources(State& state);
// Once a frame: releases the features of the set that the last draw didn't use, once no draw did for `frames` of these calls (0: never)
void ReleaseUnused(State& state, uint32_t frames);
bool UpdateSettings(State& state, VkCommandBuffer command_buffer, const SettingsData& settings);
bool Evaluate(State& state, VkCommandBuffer command_buffer, const DrawInputs<Resources::Database::Vulkan::Image>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, VkCommandBuffer_T, Resources::Database::Vulkan::Image>);
} // namespace Dlss
} // namespace Vulkan
} // namespace SR
} // namespace Effects
} // namespace Luma
