#pragma once

#include <array>
#include <optional>

#include "Effects/SuperResolution/LumaTaa.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanRequest.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

namespace Luma::Effects::SR::Vulkan::LumaTaa {
// At the output resolution, kept while SharesResources. Also held by the command buffers that use them.
struct Resources
{
   using Image = Luma::Resources::Database::Vulkan::Image;

   std::array<Image, 2> history; // Linear color, alpha the accumulated weight
   std::array<Image, 2> locks;
   std::array<Image, SR::LumaTaa::SAMPLE_TEXTURES> samples; // With HasRepeatCheck
   Image resurrection; // With HasResurrection: a texture here, not D3D's buffer
};

struct State
{
   Capabilities capabilities;
   SettingsData settings;
   SR::LumaTaa::History history;
   VkDevice device = VK_NULL_HANDLE;
   Resources resources;
   bool has_settings = false;
   std::shared_ptr<Tracking::Vulkan::FirstUse> first_use; // Of the history
   std::optional<Refusal> refusal; // Why the last draw failed
};

bool Init(State& state, VkDevice device);
void Deinit(State& state);
// Call it at each present. A worker creates the pipelines that the next draws may need, also while another provider draws, as Luma TAA may have to stand in for it.
void PreparePipelines(const State& state, const Hooks::Vulkan::DeviceDispatch& dispatch);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, VkCommandBuffer command_buffer, const SettingsData& settings);
bool Evaluate(State& state, VkCommandBuffer command_buffer, const DrawInputs<Luma::Resources::Database::Vulkan::Image>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, VkCommandBuffer_T, Luma::Resources::Database::Vulkan::Image>);
} // namespace Luma::Effects::SR::Vulkan::LumaTaa
