#pragma once

#include <memory>
#include <optional>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanFirstUses.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanRequest.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

// FSR 3 and 4, both from AMD's amd_fidelityfx_upscaler_vk.dll (FSR SDK 2.4.0 or later)
namespace Luma::Effects::SR::Vulkan::FfxFsr {
struct Library;
struct Context;

struct State
{
   Capabilities capabilities;
   SettingsData settings;
   bool want_fsr4 = false;
   bool spoof_amd = false; // For FSR 4 on a card the library wouldn't give it to
   uint64_t version_id = 0;
   VkDevice device = VK_NULL_HANDLE;
   std::shared_ptr<const Library> library; // Its contexts keep it loaded
   std::shared_ptr<Context> context; // The draw's, also held by the command buffers that use it
   FirstUses<Context> contexts;
   Resources::Database::Vulkan::Image neutral_exposure; // For a game that gives none
   std::optional<Refusal> refusal; // Why the last draw failed
};

bool Init(State& state, VkDevice device, bool want_fsr4);
void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, VkCommandBuffer command_buffer, const SettingsData& settings);
bool Evaluate(State& state, VkCommandBuffer command_buffer, const DrawInputs<Resources::Database::Vulkan::Image>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, VkCommandBuffer_T, Resources::Database::Vulkan::Image>);
} // namespace Luma::Effects::SR::Vulkan::FfxFsr
