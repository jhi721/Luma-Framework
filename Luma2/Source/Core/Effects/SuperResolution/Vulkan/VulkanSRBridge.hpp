#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Effects/SuperResolution/Vulkan/VulkanRequest.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Tracking/Vulkan/VulkanSplits.hpp"

// DLSS, FSR and XeSS for a 32 bit game, in its 64 bit Luma-Upscaler.exe. The helper works between two parts of the game's command buffer
// (Tracking::Vulkan::Splits): the first one copies the inputs to textures the helper made, the second one copies its output back. The queue
// waits for the helper, and the CPU only for its reply: at the next present, or when it's asked for another draw.
// The output has the frame's color, scaled, before the helper gets it. That's what is shown where the helper refuses, dies or takes too long.
namespace Luma::Effects::SR::Vulkan::SRBridge {
struct Session;
struct RecordedDraw;

struct State
{
   Capabilities capabilities;
   SettingsData settings;
   std::optional<Refusal> refusal;
   Type type = Type::None;
   std::shared_ptr<Session> session;
   std::shared_ptr<const Request> request; // Of the draw, for its outcome
   int phases = GetDefaultJitterPhases();
};

void RegisterShaders();

// One of a device. Its functions can be called from any thread.
std::shared_ptr<Session> CreateSession();
// Never waits for the helper's start: it's launched, then ready at a later call. False until then, and for good on a device that can't have it.
bool Connect(Session& session, const Hooks::Vulkan::DeviceDispatch& dispatch);
// Whether the device can't have it, which is logged once
bool IsRefused(Session& session);
// Why the helper's providers aren't there now, empty while they are
std::string GetStatus(Session& session);
// Before the game presents: waits for the helper's reply to the last draw, up to a limit that ends the helper
void Finish(Session& session);
// Before the draws of a provider: true once the helper can draw that with it, false while it prepares it, or why it can't. Never waits for that.
std::expected<bool, Refusal> Prepare(Session& session, const Hooks::Vulkan::DeviceDispatch& dispatch, Type type, const SettingsData& settings, const DrawParams& params,
   std::span<const Resources::Database::Vulkan::Image, INPUT_BINDINGS<int>.size()> images);
// For its last Prepare
bool IsPrepared(Session& session, Type type);
// The helper is at it
bool IsPreparing(Session& session, Type type);
// Call it at each present. A worker creates the pipelines of our passes, and no provider counts as prepared until they are ready.
void PreparePipelines(Session& session, const Hooks::Vulkan::DeviceDispatch& dispatch);
// For when no provider of the helper is selected. Does nothing while the helper is busy or has nothing to release.
void ReleaseTextures(Session& session, const Hooks::Vulkan::DeviceDispatch& dispatch);
// While the device lives, after its command buffers are forgotten
void Release(Session& session);

// What became of a draw, known after its submission
struct Outcome
{
   Type type = Type::None;
   std::shared_ptr<const Request> request;
   bool replied = false; // Otherwise the helper never got it, or was lost with it
   bool gave_up = false; // The helper was lost with each of the last draws
   bool drew = false;
   bool supported = false;
   int phases = 0;
};

std::vector<Outcome> TakeOutcomes(Session& session);

// Around the game's submit: the values its draws hand over with, then the helper's requests
class Submission
{
public:
   Submission(const Hooks::Vulkan::DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers);
   Submission(const Submission&) = delete;
   Submission& operator=(const Submission&) = delete;

   // For Splits::GetBatches
   const Tracking::Vulkan::Splits::Handoff* TakeHandoff(VkCommandBuffer part);
   void Finish(VkResult result);

private:
   struct Submitted
   {
      std::shared_ptr<const RecordedDraw> draw;
      uint64_t value = 0; // 0: the helper isn't asked, what the output was given is shown
      Tracking::Vulkan::Splits::Handoff handoff;
   };

   VkQueue queue;
   std::vector<Submitted> draws;
   size_t next = 0;
   std::shared_ptr<Session> session;
   std::unique_lock<std::mutex> lock; // The values go up in the order of the submits
};

bool Init(State& state, Type type);
void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, VkCommandBuffer command_buffer, const SettingsData& settings);
// True once it's recorded: the helper may still refuse it (Outcome)
bool Evaluate(State& state, VkCommandBuffer command_buffer, const DrawInputs<Resources::Database::Vulkan::Image>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, VkCommandBuffer_T, Resources::Database::Vulkan::Image>);
} // namespace Luma::Effects::SR::Vulkan::SRBridge
