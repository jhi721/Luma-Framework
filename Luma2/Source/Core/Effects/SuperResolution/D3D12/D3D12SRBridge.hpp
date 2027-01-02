#pragma once

#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <d3d12.h>

#include "Effects/SuperResolution/SuperResolutionFallback.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

// The client of the 64 bit helper on a 32 bit D3D12 device
namespace Luma::Effects::SR::D3D12::SRBridge {
// The state (Hooks::Lifetime) of a direct command list that Luma owns, which its owner sets on it: the helper draws between two executions, so the list has to
// end before its draw, and go on after it. The game's own lists can't. Streams of one queue are executed in the order of their draws.
struct CommandStream
{
   ID3D12CommandQueue* queue = nullptr; // The list's. It outlives the list.
   // Closes the list, executes it and opens it again, and does for it what the hooks do for the game's lists: what it used is kept until the GPU is done with it
   // (Hooks::Lifetime::D3D12). False when it can't. Nothing is bound in the list after a draw: the owner binds its own again.
   std::function<bool()> submit;
};

struct Session;

struct State
{
   std::shared_ptr<Session> session;
   Type type = Type::None;
   Capabilities capabilities;
   SettingsData settings;
   int phases = GetDefaultJitterPhases();
   std::optional<Refusal> refusal; // Why the last draw failed. None when the helper was lost: it starts again by its own rules.
};

// Starts Luma-Upscaler.exe without waiting for it
std::shared_ptr<Session> CreateSession(ID3D12Device* device);
// It's ready and running
bool Connected(const Session& session);
// Polls a starting helper, or starts another (after a delay when the last one failed). True once it's ready.
bool Reconnect(Session& session, ID3D12Device* device);
// Why it isn't connected, empty when it is
std::string GetStatus(const Session& session);
bool Initialize(State& state, Type type);
// For its last Prepare
bool IsPrepared(const Session& session, Type type);
// The helper is at it
bool IsPreparing(const Session& session, Type type);
// Before the draws of a provider: true once it can draw that, false while the helper prepares it, or why it can't. Never waits.
std::expected<bool, Refusal> Prepare(Session& session, ID3D12GraphicsCommandList* command_list, Type type, const SettingsData& settings, const DrawParams& params, const DrawInputs<ID3D12Resource>& inputs);

template <Type Kind>
bool Init(State& state, ID3D12Device*)
{
   return Initialize(state, Kind);
}

// For when no provider of the helper is selected. Releases the textures of both processes, so the next draw needs another Prepare. Never waits.
void ReleaseTextures(Session& session);
void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, ID3D12GraphicsCommandList* command_list, const SettingsData& settings);
// The inputs are in NON_PIXEL_SHADER_RESOURCE and no other state, the output in UNORDERED_ACCESS, also after it. The list is another recording then, which keeps
// them alive: whatever else the caller used before the draw and still uses, it has to reference again.
bool Evaluate(State& state, ID3D12GraphicsCommandList* command_list, const DrawInputs<ID3D12Resource>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, ID3D12GraphicsCommandList, ID3D12Resource>);
} // namespace Luma::Effects::SR::D3D12::SRBridge
