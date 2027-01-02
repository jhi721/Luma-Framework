#include "Luma.hpp"
#include "TaaProbe.hpp"
#include "TaaShaders.hpp"
#include "Upscaler.hpp"

#include <array>
#include <string_view>

using namespace Luma;

// Anvil on D3D12 (DXBC SM 5.1). The game tonemaps, then its TAA runs on the encoded image: "Upscaler.cpp" replaces it.

namespace {
constexpr std::string_view DESCRIPTION =
   "Luma for \"Assassin's Creed Valhalla\" is developed by DristoforColumb and is open source and free.\n"
   "It replaces the game's TAA with DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA.\n"
   "Set Anti-Aliasing to High (100%) and turn Adaptive Quality off in the game's graphics settings for DLAA, FSR, XeSS and Luma TAA.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "AMD FidelityFX (FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS"};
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

Settings::Value KeepDefault(const Settings::Setting& setting, const Settings::Value&)
{
   return setting.default_value;
}

const std::array SETTINGS = {
   Settings::Setting{
      .key = "TAADumpConstants",
      .label = "Dump TAA Constants",
      .tooltip = "Writes the constants of the last TAA frames, as the CPU read them, to \"acv_taa_constants.bin\" in the MCP's folder when it's set to 1. Not saved.",
      .category = "TAA",
      .visibility = Settings::Visibility::Development,
      .default_value = int32_t(0),
      .range = Settings::Range{0, 1},
      .source = Settings::Sources::Binding{&Valhalla::TaaProbe::dump},
      .live = true,
      .save_value = KeepDefault,
   },
};

// A hash has one callback: the probe watches, then the upscaler decides
Game::DrawResult OnTaa(const Game::D3D12::Call& call)
{
   Valhalla::TaaProbe::OnTaa(call);
   return Valhalla::Upscaler::OnTaa(call);
}

Game::DrawResult OnOtherTaa(const Game::D3D12::Call& call)
{
   Valhalla::TaaProbe::OnTaa(call);
   return Valhalla::Upscaler::OnOtherTaa(call);
}

Game::DrawResult OnDitherBlend(const Game::D3D12::Call& call)
{
   Valhalla::TaaProbe::OnDitherBlend(call);
   return Valhalla::Upscaler::OnDitherBlend(call);
}

void OnPresent(DeviceData& data, IDXGISwapChain* swapchain)
{
   Valhalla::TaaProbe::OnPresent(data, swapchain);
   Valhalla::Upscaler::OnPresent(data, swapchain);
}
#else
using Valhalla::Upscaler::OnDitherBlend;
using Valhalla::Upscaler::OnOtherTaa;
using Valhalla::Upscaler::OnPresent;
using Valhalla::Upscaler::OnTaa;
#endif
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "1.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS, .state = DevelopmentState::WorkInProgress});

   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12},
      .bindings = {.track_cbuffers = true, .track_compute = true},
      .textures = {.load = false},
      .samplers = {.upgrade = true, .bias_only = true}, // For the Mip Bias setting
      // The game has its own HDR output
      .swapchain = {.mode = Display::Swapchain::Mode::Native, .borderless = false},
      .sr = {.enable = true, .hdr = true, .inverted_depth = true, .mvs_jittered = false, .auto_exposure = false},
      .supported_apis = {Api::D3D12},
   });

   Valhalla::Upscaler::Register();
   SetEvents(Events{.on_init_device = &Valhalla::Upscaler::OnInitDevice, .on_present = &OnPresent});
   SetEvents(D3D12::Events{
      .on_shader_draw = {
         {Valhalla::TAA_PS, &OnTaa},
         {Valhalla::TAA_CAMERA_MOTION_PS, &OnTaa},
         {Valhalla::TAA_SKY_PS, &OnTaa},
         {Valhalla::TAA_REPROJECTED_PS, &OnOtherTaa},
         {Valhalla::TAA_UPSAMPLE_PS, &OnOtherTaa},
         {Valhalla::TAA_NATIVE_CS, &OnOtherTaa},
         {Valhalla::TAA_UPSAMPLE_CS, &OnOtherTaa},
         {Valhalla::LAST_FRAME, &OnOtherTaa},
         {Valhalla::DISABLED, &OnOtherTaa},
         {Valhalla::DITHER_BLENDS, &OnDitherBlend},
      },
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

   Valhalla::TaaProbe::Register();
   Settings::Register(SETTINGS);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
