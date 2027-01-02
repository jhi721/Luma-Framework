#pragma once

#include "Luma.hpp"

// DLAA, FSR or XeSS in place of the game's TAA at 100% resolution. The TAA draws its image with several draws, each of its own tiles: Luma draws all of it at
// the first one and skips the rest. Whatever it can't replace stays the game's.
namespace Valhalla::Upscaler {
// Init only: the setting, the shaders, the textures and the counters
void Register();

// At the draws of TAA_PS, TAA_CAMERA_MOTION_PS and TAA_SKY_PS
Luma::Game::DrawResult OnTaa(const Luma::Game::D3D12::Call& call);
// At DITHER_BLENDS, before the TAA: also draws it into a texture of Luma's, as the game only gives its output to one of the TAA's later draws
Luma::Game::DrawResult OnDitherBlend(const Luma::Game::D3D12::Call& call);
// At the game's other resolves, which Luma leaves alone: its next image starts over
Luma::Game::DrawResult OnOtherTaa(const Luma::Game::D3D12::Call& call);
void OnInitDevice(Luma::DeviceData& data);
void OnPresent(Luma::DeviceData& data, IDXGISwapChain* swapchain);
} // namespace Valhalla::Upscaler
