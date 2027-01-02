#pragma once

#include <tuple>

#include "Effects/SuperResolution/D3D12/D3D12Dlss.hpp"
#include "Effects/SuperResolution/D3D12/D3D12FfxFsr.hpp"
#include "Effects/SuperResolution/D3D12/D3D12XeSS.hpp"
#include "Effects/SuperResolution/SuperResolutionProviders.hpp"

// The upscalers' SDKs on a D3D12 device: the game's, or the one of the 32-bit games' helper
namespace Luma::Effects::SR::D3D12::Native {
using DlssProvider = Providers::Provider<Type::Dlss, Dlss::State, &Dlss::Init>;
using Fsr3Provider = Providers::Provider<Type::Fsr3, FfxFsr::State, [](FfxFsr::State& state, ID3D12Device* device) {
   return FfxFsr::Init(state, device, false);
}>;
using Fsr4Provider = Providers::Provider<Type::Fsr4, FfxFsr::State, [](FfxFsr::State& state, ID3D12Device* device) {
   return FfxFsr::Init(state, device, true);
}>;
using XeSSProvider = Providers::Provider<Type::XeSS, XeSS::State, &XeSS::Init>;
// FSR 4 must establish AMD spoofing before FSR 3's first query into the shared upscaler DLL.
template <typename... Others>
using Backends = Providers::Set<DlssProvider, Fsr4Provider, Fsr3Provider, XeSSProvider, Others...>;

// Under the same lock as their draws, whichever one is active
template <typename... Set>
void ReleaseRetired(Providers::Set<Set...>& backends)
{
   Dlss::ReleaseRetired(std::get<DlssProvider>(backends.providers).state);
}
} // namespace Luma::Effects::SR::D3D12::Native
