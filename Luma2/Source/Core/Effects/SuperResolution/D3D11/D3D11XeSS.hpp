#pragma once

#include <cstdint>
#include <optional>

#include <Windows.h>
#include <d3d11.h>

#include "Effects/SuperResolution/SuperResolutionFallback.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

namespace Luma {
namespace Display {
namespace D3D11 {
namespace D3D12Interop {
struct Context;
} // namespace D3D12Interop
} // namespace D3D11
} // namespace Display

namespace Effects {
namespace SR {
namespace D3D11 {
namespace XeSS {
struct State
{
   Capabilities capabilities;
   SettingsData settings;
   Display::D3D11::D3D12Interop::Context* interop = nullptr;
   HMODULE module = nullptr;
   bool native_dx11 = false;
   void* fn_create_context = nullptr;
   void* fn_init_11 = nullptr;
   void* fn_execute_11 = nullptr;
   void* fn_init_12 = nullptr;
   void* fn_execute_12 = nullptr;
   void* fn_destroy_context = nullptr;
   void* fn_get_optimal = nullptr;
   void* fn_set_velocity_scale = nullptr;
   void* fn_set_exposure_multiplier = nullptr;
   void* context = nullptr;
   uint64_t last_use = 0; // The interop's fence, without native_dx11
   bool context_initialized = false;
   bool exposure_texture = false; // The context was initialized to take the game's exposure texture
   bool responsive_mask = false; // Likewise its reactive mask, XeSS's responsive pixel mask
   std::optional<Math::float2> velocity_scale;
   std::optional<float> exposure_multiplier;
   std::optional<Refusal> refusal; // Why the last draw failed
};

bool Init(State& state, ID3D11Device* device, Display::D3D11::D3D12Interop::Context* interop);
void Deinit(State& state);
void ReleaseResources(State& state);
bool UpdateSettings(State& state, ID3D11DeviceContext* context, const SettingsData& settings);
bool Evaluate(State& state, ID3D11DeviceContext* context, const DrawInputs<ID3D11Resource>& inputs, const DrawParams& params);
int GetJitterPhases(const State& state);

static_assert(SrBackend<State, ID3D11DeviceContext, ID3D11Resource>);
} // namespace XeSS
} // namespace D3D11
} // namespace SR
} // namespace Effects
} // namespace Luma
