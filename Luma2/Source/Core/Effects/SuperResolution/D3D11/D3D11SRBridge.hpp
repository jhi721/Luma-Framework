#pragma once

#include <d3d11.h>
#include <expected>
#include <memory>
#include <optional>
#include <string>

#include "Effects/SuperResolution/SRBridgeSession.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

namespace Luma::Effects::SR::Bridge {
struct Session;

struct State
{
   std::shared_ptr<Session> session;
   Type type = Type::None;
   Capabilities capabilities;
   SettingsData settings;
   int phases = GetDefaultJitterPhases();
};

// Starts Luma-Upscaler.exe without waiting for it
std::shared_ptr<Session> CreateSession(ID3D11Device* device);
// It's ready and running
bool Connected(const Session& session);
// Polls a starting helper, or starts another (after a delay when the last one failed). True once it's ready.
bool Reconnect(Session& session, ID3D11Device* device);
bool Initialize(State& state, Type type);
// For its last Prepare
bool IsPrepared(const Session& session, Type type);
// The helper is at it
bool IsPreparing(const Session& session, Type type);
// What a draw needs. Empty if an input isn't a 2D texture.
std::optional<Preparation> GetPreparation(Type type, const SettingsData& settings, const DrawInputs<ID3D11Resource>& inputs);
// Before the draws of a provider: true once it can draw that, false while the helper prepares it, or why it can't. Never waits.
std::expected<bool, std::string> Prepare(Session& session, const Preparation& wanted, const DrawParams& params);

template <Type Kind>
bool Init(State& state, ID3D11Device*)
{
   return Initialize(state, Kind);
}

void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, ID3D11DeviceContext* context, const SettingsData& settings);
bool Evaluate(State& state, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, ID3D11DeviceContext, ID3D11Resource>);
} // namespace Luma::Effects::SR::Bridge
