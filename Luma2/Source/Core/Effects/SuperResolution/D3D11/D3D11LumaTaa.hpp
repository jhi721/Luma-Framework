#pragma once

#include <array>
#include <optional>

#include <d3d11.h>
#include <wrl/client.h>

#include "Effects/SuperResolution/LumaTaa.hpp"
#include "Effects/SuperResolution/SuperResolutionFallback.hpp"

namespace Luma::Effects::SR::D3D11::LumaTaa {
struct Texture
{
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
   Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
};

// At the output resolution, kept while SharesResources
struct Resources
{
   Microsoft::WRL::ComPtr<ID3D11Buffer> cbuffer;
   Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler;
   std::array<Texture, 2> history; // Linear color, alpha the accumulated weight
   std::array<Texture, 2> locks;
   std::array<Texture, SR::LumaTaa::SAMPLE_TEXTURES> samples; // With HasRepeatCheck
   // With HasResurrection. Structured, as D3D11 only reads typed views of one 32 bit channel.
   Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> resurrection;
};

struct State
{
   Capabilities capabilities;
   SettingsData settings;
   SR::LumaTaa::History history;
   Resources resources;
   // Kept while the same resources come back
   Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> color, depth, motion_vectors, reactive_mask;
   Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output;
   std::optional<Refusal> refusal; // Why the last draw failed
};

bool Init(State& state, ID3D11Device* device);
void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, ID3D11DeviceContext* context, const SettingsData& settings);
bool Evaluate(State& state, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, ID3D11DeviceContext, ID3D11Resource>);
} // namespace Luma::Effects::SR::D3D11::LumaTaa
