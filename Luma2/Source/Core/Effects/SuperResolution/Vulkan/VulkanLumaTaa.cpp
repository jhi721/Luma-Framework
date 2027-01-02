#include "Effects/SuperResolution/Vulkan/VulkanLumaTaa.hpp"

#include <algorithm>
#include <span>
#include <string_view>
#include <utility>

#include "Draw/Draw.hpp"
#include "Draw/Vulkan/VulkanDrawObjects.hpp"
#include "Effects/SuperResolution/SuperResolutionKeys.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Settings/Settings.hpp"

namespace Luma::Effects::SR::Vulkan::LumaTaa {
namespace {
using namespace SR::LumaTaa;
namespace DB = Luma::Resources::Database;
using DB::Vulkan::Image;
constexpr bool LINEAR_FIRST = true; // Evaluate's

bool CreateResources(const Hooks::Vulkan::DeviceDispatch& dispatch, const SettingsData& settings, Resources& resources)
{
   const auto create = [&](std::string_view name, VkFormat format, uint32_t scale, std::span<Image> textures) {
      for (Image& texture : textures)
      {
         texture = DB::Vulkan::CreateTexture(dispatch,
            {.name = std::string(name), .format = format, .extent = {settings.output_width * scale, settings.output_height * scale, 1}, .usage = VK_IMAGE_USAGE_STORAGE_BIT});
         if (!texture)
            return false;
      }
      return true;
   };
   const VkFormat lock_format = settings.luma_taa_quality >= MEDIUM_QUALITY ? VK_FORMAT_R32_UINT : VK_FORMAT_R16_UINT;
   return create("Luma TAA history", VK_FORMAT_R16G16B16A16_SFLOAT, HasHistory2x(settings) ? 2 : 1, resources.history) &&
      create("Luma TAA lock", lock_format, 1, resources.locks) &&
      (!HasRepeatCheck(settings) || create("Luma TAA sample", VK_FORMAT_R16_UINT, 1, resources.samples)) &&
      (!HasResurrection(settings) || create("Luma TAA resurrection", VK_FORMAT_R32G32_UINT, 1, {&resources.resurrection, 1}));
}
} // namespace

bool Init(State& state, VkDevice device)
{
   Deinit(state);
   state.capabilities.initialized = true;
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !GetOptions().luma_taa)
      return false;
   // Hooks::Vulkan::DeviceRequirements adds them where the device has them
   if (!dispatch->creation.HasStorageWithoutFormat())
   {
      Log::Info("SR: Vulkan Luma TAA not available, the device can't use storage images without their format in the shader");
      return false;
   }
   state.device = device;
   state.capabilities.supported = true;
   return true;
}

void Deinit(State& state)
{
   state = {};
}

void PreparePipelines(const State& state, const Hooks::Vulkan::DeviceDispatch& dispatch)
{
   if (!state.capabilities.supported)
      return;
   for (const uint64_t shader : GetShaderHashes(uint32_t(std::max(Settings::Get(Keys::SR_LUMA_TAA_QUALITY), 0))))
      Draw::Vulkan::PreparePipeline(dispatch, shader, LINEAR_FIRST);
}

void ReleaseResources(State& state)
{
   state.resources = {};
   state.history.valid = false;
   state.settings = {};
   state.has_settings = false;
}

bool UpdateSettings(State& state, VkCommandBuffer, const SettingsData& settings)
{
   if (!state.capabilities.supported)
      return false;
   if (!Supports(settings))
   {
      state.refusal = {"the render resolution is above the output's"};
      return false;
   }
   if (state.has_settings && SharesResources(state.settings, settings))
   {
      state.settings = settings;
      return true;
   }
   // Each quality level has its own resources, and another level's locks mean nothing here: start over
   ReleaseResources(state);
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(state.device);
   if (!dispatch)
      return false;
   Hooks::Scope::Guard scope;
   if (!CreateResources(*dispatch, settings, state.resources))
   {
      state.resources = {};
      state.refusal = {"the device has no memory for its textures", true};
      return false;
   }
   state.settings = settings;
   state.has_settings = true;
   return true;
}

bool Evaluate(State& state, VkCommandBuffer command_buffer, const DrawInputs<Image>& inputs, const DrawParams& params)
{
   const SettingsData& settings = state.settings;
   const Resources& resources = state.resources;
   if (!Supports(settings, params))
   {
      state.refusal = {"the draw's render resolution isn't one that the game announced", true}; // It may announce it a frame later
      return false;
   }
   const uint64_t shader = GetShaderHash(settings);
   const Hooks::Vulkan::DeviceDispatch* const dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   if (!dispatch || !Draw::Vulkan::PreparePipeline(*dispatch, shader, LINEAR_FIRST))
   {
      // Still compiling, here or in the driver: the game's own draw runs meanwhile
      state.history.valid = false;
      return false;
   }

   // Nothing was drawn into it: it's black
   if (state.first_use && state.first_use->state == Tracking::Vulkan::FirstUse::State::Dropped)
      state.history.valid = false;
   if (!state.history.valid)
      state.first_use = Tracking::Vulkan::AddFirstUse(command_buffer);
   const uint32_t write = state.history.GetWriteIndex();
   const auto sample = [&](uint32_t draws_ago) { return resources.samples[state.history.GetSampleIndex(draws_ago)]; };
   // Without a texture a register reads zero
   const std::array<Image, SRV_COUNT> sources = {*inputs.source_color, *inputs.depth_buffer, *inputs.motion_vectors, resources.history[write ^ 1], sample(JITTER_PHASES),
      resources.locks[write ^ 1], sample(1), inputs.bias_mask ? *inputs.bias_mask : Image()};
   const Constants constants = BeginDraw(state.history, settings, params, inputs.bias_mask != nullptr);
   const bool drew = Draw::Vulkan::DispatchCompute(command_buffer,
      {.shader = shader,
         .inputs = {.sources = sources, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = LINEAR_FIRST},
         .outputs = {resources.history[write], *inputs.output_color, resources.resurrection, resources.locks[write], sample(0)},
         .groups = {(settings.output_width + 7) / 8, (settings.output_height + 7) / 8, 1}});
   if (drew)
      SR::LumaTaa::FinishDraw(state.history);
   else
   {
      state.history.valid = false;
      state.refusal = {"its pass couldn't be recorded (see Luma.log)", true};
   }
   return drew;
}

int GetJitterPhases(const State& state)
{
   return ComputeJitterPhases(state.settings);
}
} // namespace Luma::Effects::SR::Vulkan::LumaTaa
