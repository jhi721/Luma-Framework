#include "Luma.hpp"

#include <array>
#include <string_view>

using namespace Luma;

// Anvil on D3D12 (DXBC SM 5.1). Changes nothing yet: the baseline for the captures of the game's own frame.

namespace {
constexpr std::string_view DESCRIPTION =
   "Luma for \"Assassin's Creed Valhalla\" is developed by DristoforColumb and is open source and free.\n"
   "This version changes nothing in the game's image.";
constexpr std::string_view CREDITS[] = {"DristoforColumb"};
constexpr Game::Link LINKS[] = {{"Buy DristoforColumb a Coffee on ko-fi", "https://ko-fi.com/dristoforcolumb"}, {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};

#if DEVELOPMENT
// From the names in the game's "ShaderDataDX12.bin"
constexpr std::array<uint32_t, 2> TAA = {0xA72D654C, 0x4E228BDA}; // PS, CS
constexpr std::array<uint32_t, 2> TAA_DITHER = {0x803C6C74, 0x1B1D8C5C};
constexpr std::array<uint32_t, 2> TAA_SKY = {0xA197DFD1, 0x9FD14D10};
constexpr std::array<uint32_t, 1> RESPONSIVE_AA = {0xB82D6EA3};
constexpr std::array<uint32_t, 1> DITHER_BLEND = {0x83F6536B};
constexpr std::array<uint32_t, 1> LUT_TONEMAP = {0xB054D3BA};
constexpr std::array<uint32_t, 2> LUT_GRADE = {0x31C94FF8, 0x008DDEDF}; // Float, UNORM
constexpr std::array<uint32_t, 1> LUT_UI = {0xA91FBC05};
constexpr std::array<uint32_t, 2> HDR_LIGHTING = {0x53331A9D, 0x3F23555A};
constexpr std::array<uint32_t, 1> UI_COMPOSITE_SCRGB = {0xEF757BEB};
constexpr std::array<uint32_t, 1> UI_COMPOSITE_HDR10 = {0x11856D93};
constexpr std::array<uint32_t, 1> UI_COMPOSITE_SDR = {0xFE824E28};
#endif
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "1.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS, .state = DevelopmentState::WorkInProgress});

   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12},
      .textures = {.load = false},
      // The game has its own HDR output
      .swapchain = {.mode = Display::Swapchain::Mode::Native, .borderless = false},
      .supported_apis = {Api::D3D12},
   });

#if DEVELOPMENT
   Shaders::Database::SetDebugName("TAA", TAA);
   Shaders::Database::SetDebugName("TAA Dither", TAA_DITHER);
   Shaders::Database::SetDebugName("TAA Sky", TAA_SKY);
   Shaders::Database::SetDebugName("Responsive AA", RESPONSIVE_AA);
   Shaders::Database::SetDebugName("Dither Blend", DITHER_BLEND);
   Shaders::Database::SetDebugName("LUT Tonemap", LUT_TONEMAP);
   Shaders::Database::SetDebugName("LUT Grade", LUT_GRADE);
   Shaders::Database::SetDebugName("LUT UI", LUT_UI);
   Shaders::Database::SetDebugName("HDR Lighting", HDR_LIGHTING);
   Shaders::Database::SetDebugName("UI Composite scRGB", UI_COMPOSITE_SCRGB);
   Shaders::Database::SetDebugName("UI Composite HDR10", UI_COMPOSITE_HDR10);
   Shaders::Database::SetDebugName("UI Composite SDR", UI_COMPOSITE_SDR);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
