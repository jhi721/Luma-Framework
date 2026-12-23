#include "Luma.hpp"
#include "Draw/Draw.hpp"
#include "Effects/MotionVectors/D3D11/D3D11MotionVectors.hpp"
#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "System/MemoryScan.hpp"
#include "UI/UI.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <mutex>
#include <optional>
#include <safetyhook.hpp>
#include <span>
#include <utility>
#include <vector>
#include <wrl/client.h>

using namespace Luma;
using Microsoft::WRL::ComPtr;

namespace {
// XeGTAO's own objects, made at the SSAO texture's size (see "CreateGtaoScratch")
struct GtaoScratch
{
   Math::uint2 size = {};
   uint32_t last_frame = 0; // GameDeviceData::frame of the last run
   std::array<ComPtr<ID3D11UnorderedAccessView>, 5> depth_mip_uavs; // R32F view space depth pyramid
   ComPtr<ID3D11ShaderResourceView> depth_mips;
   ComPtr<ID3D11SamplerState> point_clamp;
   // On the game's SSAO texture (it holds the resource, so its address can't be reused)
   ComPtr<ID3D11UnorderedAccessView> ssao_uav;
   // The history's camera: AMBIENT_PARAMS' head at its last write, and that frame
   ComPtr<ID3D11Buffer> previous_ambient_params;
   ComPtr<ID3D11Buffer> history_weight;
   uint32_t history_frame = 0;
};
} // namespace

struct Luma::Game::GameDeviceData
{
   uint32_t frame = 1;
   // Decided at present for the whole next frame
   bool sr_active = false;
   bool smaa = false;
   bool t2x = false;
   bool xegtao = false;
   // The last frame's
   bool temporal = false; // The game's TAA pass ran (vanilla, SR or SMAA T2x)
   bool scene = false; // The tonemap ran
   bool reset_sr = true;

   bool sr_drawn = false;
   bool swapchain_target = false; // The video being drawn goes to the swapchain
   ComPtr<ID3D11ShaderResourceView> depth; // This frame's scene depth, from the ambient, for SMAA's predication
   // For the upscalers' exposure, from the luminance measure's last run (see "MeasureLuminance")
   ComPtr<ID3D11ShaderResourceView> luminance; // LuminanceOutput
   ComPtr<ID3D11Buffer> hdr_params; // A copy of HDR_PARAMS' head

   bool ssao_chain_ran = false; // The game's SSAO is on (any level but Off)
   bool gtao_tried = false;
   bool gtao_succeeded = false; // On the last try
   GtaoScratch gtao;
   ComPtr<ID3D11ShaderResourceView> object_motion; // G-buffer RT3, the TAA's t3, for the AO history

   bool t2x_pending = false; // The TAA was replaced and T2x hasn't drawn yet
   bool t2x_resolved = false;
   bool t2x_history = false; // The previous frame resolved
   float t2x_subsample = 0.f;
   ComPtr<ID3D11UnorderedAccessView> t2x_scene_uav;
};

namespace {
using Game::DrawResult;
using Game::D3D11::Call;
using Math::uint2;
namespace DB = Resources::Database;
namespace SR = Effects::SR;
namespace MV = Effects::MotionVectors;

// Saints Row: The Third Remastered is an x64 D3D11 game. See "Includes/Tonemap.hlsl", "Compose_0x########.ps_5_0.hlsl" and
// "Luma_SRTTR_XeGTAO.hlsl" for what its passes do.
constexpr uint32_t TAA[] = {0xAB470526, 0x629C161F, 0x8E309763, 0x7D190953};
constexpr uint32_t TONEMAP[] = {0x941A9154, 0x835784B0, 0xAB466B4A, 0xFEDD50B7};
constexpr uint32_t BLOOM_PREFILTER[] = {0xDE507C94};
constexpr uint32_t LUMINANCE_MEASURE[] = {0xD1002D5F, 0xDC71AD5E}; // Adapted, locked
// The final compose of the scene, film noise and GUI layer: the SDR permutation and every HDR_DISPLAY one, then those without a scene
constexpr uint32_t COMPOSE[] = {0xFCCD77CD, 0xADB2056B, 0xEB9D7036, 0x50DC2D70, 0x7083C926, 0xCE7FF710, 0xA11A22A3, 0x681958CA, 0x3D126636};
constexpr uint32_t COMPOSE_GUI[] = {0x79D0B6FF, 0x8DFF00F4, 0x3EA6C5A9, 0x1AD38FF6, 0xDEEDDD60, 0x281056F7, 0x818B5759, 0xC165ACD1};
constexpr uint32_t FXAA[] = {0xD928AE8D};
constexpr uint32_t AMBIENT[] = {0xFD45DCA7};
constexpr uint32_t VIDEO[] = {0xE85564EB};
constexpr uint32_t FOG = 0x4A1159BE; // Distance and height fog, computed from the depth
// MiniEngine's SSAO, every quality level's passes. Only the ambient reads their final output (its t2), which XeGTAO writes instead.
// Prepare 1 runs first at any level but Off, which only linearizes and clears the SSAO to 1 once.
constexpr uint32_t SSAO_PREPARE_1 = 0x2F4B251B;
constexpr uint32_t SSAO[] = {SSAO_PREPARE_1, 0xAC38984B, 0x1DEB634A, 0xDE09F597, 0x23EF0DBA, 0x7378361E, 0x07B179C3, 0x7281BC27};

// What XeGTAO and SMAA T2x can't run without
constexpr std::initializer_list<uint64_t> GTAO_SHADERS = {"SRTTR_GTAO_Prefilter"_h, "SRTTR_GTAO_Main"_h, "SRTTR_GTAO_Denoise"_h, "SRTTR_GTAO_Apply"_h};
constexpr std::initializer_list<uint64_t> T2X_SHADERS = {"SMAA_Edge_PS"_h, "SMAA_T2x_Weights_PS"_h, "SMAA_T2x_Blend_PS"_h, "SMAA_T2x_Resolve_PS"_h, "SRTTR_SceneEncode"_h, "SRTTR_SceneDecode"_h};

// Luma_SRTTR_XeGTAO.hlsl's constant buffers: the ambient's AMBIENT_PARAMS, its head (Projection to RenderOffset) from the previous frame,
// and the history's weight
constexpr UINT AMBIENT_PARAMS_SLOT = 10;
constexpr UINT PREVIOUS_AMBIENT_PARAMS_SLOT = 9;
constexpr UINT HISTORY_WEIGHT_SLOT = 11;
constexpr UINT AMBIENT_PARAMS_HISTORY_BYTES = 13 * 16;
// The head of the tonemap's and the luminance measure's HDR_PARAMS, up to KeyValue, for "Luma_SRTTR_Exposure.cs_5_0.hlsl"
constexpr UINT HDR_PARAMS_SLOT = 10;
constexpr UINT HDR_PARAMS_HEAD_BYTES = 3 * 16;
// XeGTAO's own objects go after this many presents without it (~5 s at 120 fps)
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;
#if DEVELOPMENT || TEST
float GtaoFinalValuePower = 1.2f; // With "EFFECT_RADIUS" 0.4 (see "Luma_SRTTR_XeGTAO.hlsl" for how it compares to the vanilla SSAO)
float GtvbaoFinalValuePower = 0.6f; // ~1.1x XeGTAO's darkening, as in Saints Row: The Third
float GtaoRadiusOverride = 0.f; // > 0 overrides the shader's EFFECT_RADIUS (metres)
float GtaoHistoryWeight = 0.9f; // While the noise cycles, 0 turns the history off
#else
constexpr float GtaoFinalValuePower = 1.2f;
constexpr float GtvbaoFinalValuePower = 0.6f;
constexpr float GtaoRadiusOverride = 0.f;
constexpr float GtaoHistoryWeight = 0.9f;
#endif
#if DEVELOPMENT
int32_t GtaoDebugView = 0;
#else
constexpr int32_t GtaoDebugView = 0;
#endif

// The reactive and transparency & composition masks, written by the blended draws between the frame's first ambient draw and its TAA
// dispatch, past the G-buffer's 4 targets. The depth tested ones (neon signs, glass, coronas, decals) get none: thin neon tubes would
// shake. Neither does the fog ("BlendedDraw"). The particles draw at half resolution and reach the scene through an upsample without
// depth (PS 0x91B8DA8D, premultiplied).
constexpr MV::D3D11::Config MASKS = {.reactive_slot = 4, .masks_only = true};
#if DEVELOPMENT
int32_t ReactiveMask = 1; // 0 or 1
float ReactiveScale = 1.f; // The blended draws' reactivity, scaled (AMD's default 1)
float ReactiveThreshold = 0.5f; // Under it 0, over it 0.9 (AMD's 0.2, but lower than 0.5 shakes static glows). 0: the scaled reactivity.
#else
constexpr int32_t ReactiveMask = 1;
constexpr float ReactiveScale = 1.f;
constexpr float ReactiveThreshold = 0.5f;
#endif

// SRTTR.exe code and data the jitter patches and SR use. The Steam (PE TimeDateStamp 0x60EE85F4), GOG (0x608DDEF7) and Epic (0x617A5EF9) builds
// have the same camera projection build function (see "CameraBuildDetour()") at different addresses, so it's found by signature and everything else
// is an offset into it or the target of one of its RIP relative operands. "0x14..." addresses in comments are from the Steam build.
struct GameAddresses
{
   uint8_t* camera_build = nullptr;
   uint8_t* jitter_pattern_8x = nullptr;
   uint8_t* jitter_index_mask_high_bytes[2] = {};
   int32_t* jitter_mode = nullptr;
};

// The head of the Halton lookup that replaces the 8x jitter pattern code (see "InstallHaltonJitterPattern()"): mov eax, [rsi+0x59C];
// and eax, 15; lea rdx, [rip+0x10]
constexpr uint8_t HALTON_STUB_PREFIX[] = {0x8B, 0x86, 0x9C, 0x05, 0x00, 0x00, 0x83, 0xE0, 0x0F, 0x48, 0x8D, 0x15, 0x10, 0x00, 0x00, 0x00};

// All null for an unknown build; only scanned once
const GameAddresses& GetGameAddresses()
{
   static const GameAddresses addresses = []() {
      GameAddresses result;
      // mov rax, rsp; push rbx; push rbp; push rsi; push rdi; sub rsp, 0xA8; mov edx, [rip+?]; lea rdi, [rip+?];
      // movaps [rax-0x38], xmm6; mov rsi, rcx; movaps [rax-0x48], xmm7; movaps [rax-0x58], xmm8
      // clang-format off
         constexpr std::array<System::Memory::BytePattern, 43> camera_build_pattern = {{
            0x48, 0x8B, 0xC4, 0x53, 0x55, 0x56, 0x57, 0x48, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00, 0x8B, 0x15, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, 0x48, 0x8D,
            0x3D, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, 0x0F, 0x29, 0x70, 0xC8, 0x48, 0x8B, 0xF1, 0x0F, 0x29, 0x78, 0xB8, 0x44, 0x0F, 0x29, 0x40, 0xA8
         }};
      // clang-format on
      const std::vector<std::byte*> matches = System::Memory::ScanModuleForPattern(camera_build_pattern);
      if (matches.size() != 1)
         return result;
      uint8_t* function = reinterpret_cast<uint8_t*>(matches[0]);
      if (function[0x11B] != 0xE8 || function[0x128] != 0x83 || function[0x129] != 0x3D || function[0x12E] != 0xFF || function[0x146] != 0x8B || function[0x147] != 0x0D)
         return result;
      // The 8x pattern block: mov eax, [rsi+0x59C]; and eax, 0x80000007 ... ja (+0x17) to the shared scaling code, or the Halton lookup a
      // previous load of Luma in this process installed there
      constexpr uint8_t jitter_pattern_8x_start[] = {0x8B, 0x86, 0x9C, 0x05, 0x00, 0x00, 0x25, 0x07, 0x00, 0x00, 0x80};
      uint8_t* jitter_pattern_8x = function + 0x175;
      const bool jitter_pattern_8x_original = std::memcmp(jitter_pattern_8x, jitter_pattern_8x_start, sizeof(jitter_pattern_8x_start)) == 0 && jitter_pattern_8x[0x17] == 0x0F && jitter_pattern_8x[0x18] == 0x87;
      if (!jitter_pattern_8x_original && std::memcmp(jitter_pattern_8x, HALTON_STUB_PREFIX, sizeof(HALTON_STUB_PREFIX)) != 0)
         return result;
      // The 2x and 4x mask high bytes, 0x00 if a previous load of Luma already patched them
      uint8_t* jitter_index_mask_high_bytes[] = {function + 0x2C6, function + 0x252};
      for (const uint8_t* byte : jitter_index_mask_high_bytes)
      {
         if (*byte != 0x80 && *byte != 0x00)
            return result;
      }
      // Target of the rel32 at "offset", in an instruction that has "trailing_bytes" after it
      const auto rip_target = [function](size_t offset, size_t trailing_bytes) { return function + offset + sizeof(int32_t) + trailing_bytes + *reinterpret_cast<const int32_t*>(function + offset); };
      result.camera_build = function;
      result.jitter_pattern_8x = jitter_pattern_8x;
      std::copy(std::begin(jitter_index_mask_high_bytes), std::end(jitter_index_mask_high_bytes), result.jitter_index_mask_high_bytes);
      result.jitter_mode = reinterpret_cast<int32_t*>(rip_target(0x148, 0));
      return result;
   }();
   return addresses;
}

// TAA jitter pattern (int, .data, static 1): 0 none, 1 D3D 2x MSAA, 2 4x, 3 8x (switch at 0x14089B886, indexed by the camera's +0x59C counter).
// The counter starts near -2^24, and the pattern index is taken with a signed modulo ("and reg, 0x8000000N" + sign fixup), so the index is 0 or
// negative and only entry 0 of each pattern is ever used, once per pattern length (every other frame for the vanilla 2x pattern).
constexpr int32_t VANILLA_JITTER_MODE = 1;
constexpr int32_t HALTON_JITTER_MODE = 3; // SR, see "InstallHaltonJitterPattern()"

// "Fix Native TAA Jitter": clearing the sign bit of the 2x and 4x masks (their high bytes, 0x14089BA06 and 0x14089B992) makes the index "counter & N",
// so every offset of the pattern cycles. The game's TAA is tuned for its 2x pattern: the 8x Halton one of SR makes it flicker.
// Cheap when the bytes already match, so it can run every frame
void SetJitterIndexFix(bool enable)
{
   const uint8_t mask_high_byte = (enable ? 0x00 : 0x80);
   for (uint8_t* byte : GetGameAddresses().jitter_index_mask_high_bytes)
   {
      if (byte && *byte != mask_high_byte)
      {
         System::Memory::PatchMemory(byte, &mask_high_byte, 1);
      }
   }
}

// The 8x pattern code (only reached in jitter mode 3, from 0x14089B8B5 up to the 4x one at 0x14089B987) is replaced with a Halton (2, 3) table lookup,
// indexed by the camera counter (& 15, which is fine for its negative values), then jumps to the shared code that scales the offset by 0.125 / resolution.
// Offsets are in 1/16 pixels like the game's patterns (x right, y up). SR reads the resulting projection jitter back from the camera.
constexpr size_t JITTER_PATTERN_8X_SIZE = 0xD2;

// Installed once, while the game still uses the 2x pattern, as the other camera thread might run the 8x one
bool InstallHaltonJitterPattern()
{
   uint8_t* block = GetGameAddresses().jitter_pattern_8x;
   // Already installed by a previous load of Luma in this process: the "ja" operand read below is table data by now
   if (!block)
      return false;
   if (std::memcmp(block, HALTON_STUB_PREFIX, sizeof(HALTON_STUB_PREFIX)) == 0)
      return true;
   std::array<uint8_t, JITTER_PATTERN_8X_SIZE> bytes;
   std::memcpy(bytes.data(), block, JITTER_PATTERN_8X_SIZE); // The rest of the block stays original
   // clang-format off
      constexpr uint8_t code[] = {
         0x8B, 0x86, 0x9C, 0x05, 0x00, 0x00, // mov eax, [rsi+0x59C]
         0x83, 0xE0, 0x0F,                   // and eax, 15
         0x48, 0x8D, 0x15, 0x10, 0x00, 0x00, 0x00, // lea rdx, [rip+0x10] (the table, right after this code)
         0xF3, 0x0F, 0x10, 0x0C, 0xC2,       // movss xmm1, [rdx+rax*8] (x)
         0xF3, 0x0F, 0x10, 0x74, 0xC2, 0x04, // movss xmm6, [rdx+rax*8+4] (y)
         0xE9, 0x00, 0x00, 0x00, 0x00,       // jmp to the block's "ja" target (0x14089BA3B), set below
      };
   // clang-format on
   static_assert(std::equal(std::begin(HALTON_STUB_PREFIX), std::end(HALTON_STUB_PREFIX), std::begin(code)));
   std::memcpy(bytes.data(), code, sizeof(code));
   const uint8_t* ja_target = block + 0x1D + *reinterpret_cast<const int32_t*>(block + 0x19);
   const int32_t jmp_offset = static_cast<int32_t>(ja_target - (block + sizeof(code)));
   std::memcpy(bytes.data() + sizeof(code) - sizeof(jmp_offset), &jmp_offset, sizeof(jmp_offset));
   for (unsigned int i = 0; i < 16; i++)
   {
      const unsigned int phase = i % SR::GetDefaultJitterPhases();
      const float offset[2] = {SR::HaltonSequence(phase, 2) * 16.f, SR::HaltonSequence(phase, 3) * -16.f};
      std::memcpy(bytes.data() + sizeof(code) + i * sizeof(offset), offset, sizeof(offset));
   }
   return System::Memory::PatchMemory(block, bytes.data(), JITTER_PATTERN_8X_SIZE);
}

// Camera projection build (camera in rcx), called many times per frame on the thread that also issues the frame's draws.
// It writes the projection at camera+0xE0 (row major): row 1 y scale (cot(fov_y/2)) at +0xF4, row 2 jitter (NDC) at +0x100/+0x104.
// Near and far are at +0x530/+0x534. The jitter pattern index is the camera's +0x59C counter.
// Only jitters if TAA passes the gate (0x140908A90) and [0x1411DCF40] == -1.
using CameraBuildFunc = uint64_t (*)(uint8_t* camera, void* rdx, void* r8, void* r9);
CameraBuildFunc camera_build_original = nullptr;

// The values of the last camera built on this thread, copied right after the build so the camera can't be read after being freed
struct CameraData
{
   float jitter_x = 0.f; // NDC
   float jitter_y = 0.f; // NDC
   float projection_x_scale = 0.f;
   float projection_y_scale = 0.f;
   float near_plane = 0.f;
   float far_plane = 0.f;
   bool valid = false;
};

thread_local CameraData last_built_camera;

uint64_t CameraBuildDetour(uint8_t* camera, void* rdx, void* r8, void* r9)
{
   const uint64_t result = camera_build_original(camera, rdx, r8, r9);
   last_built_camera.jitter_x = *reinterpret_cast<const float*>(camera + 0x100);
   last_built_camera.jitter_y = *reinterpret_cast<const float*>(camera + 0x104);
   last_built_camera.projection_x_scale = *reinterpret_cast<const float*>(camera + 0xE0);
   last_built_camera.projection_y_scale = *reinterpret_cast<const float*>(camera + 0xF4);
   last_built_camera.near_plane = *reinterpret_cast<const float*>(camera + 0x530);
   last_built_camera.far_plane = *reinterpret_cast<const float*>(camera + 0x534);
   last_built_camera.valid = true;

   return result;
}

safetyhook::InlineHook camera_hook;
bool halton_installed = false;

// What both temporal paths need: the projection jitter of the frame ("last_built_camera")
bool HasCameraHook()
{
   return camera_build_original != nullptr;
}

bool CanUseSuperResolution()
{
   return HasCameraHook() && halton_installed;
}

void OnInitDevice(DeviceData&)
{
   // SteamStub has unpacked the game code by device creation. The game still uses its 2x pattern here.
   static std::once_flag once;
   std::call_once(once, [] {
      const auto& addresses = GetGameAddresses();
      if (!addresses.camera_build)
         return;
      auto hook = safetyhook::InlineHook::create(addresses.camera_build, &CameraBuildDetour, safetyhook::InlineHook::StartDisabled);
      if (!hook)
         return;
      camera_hook = std::move(*hook);
      camera_build_original = camera_hook.original<CameraBuildFunc>();
      if (!camera_hook.enable())
      {
         camera_hook.reset();
         camera_build_original = nullptr;
         return;
      }
      halton_installed = InstallHaltonJitterPattern();
   });
}

void OnDestroyDevice(DeviceData&)
{
   if (auto* const mode = GetGameAddresses().jitter_mode)
      *mode = VANILLA_JITTER_MODE;
   SetJitterIndexFix(false);
}

void OnInitSwapchain(DeviceData& data, IDXGISwapChain*, bool)
{
   auto& game = *data.game;
   game.depth.Reset();
   game.luminance.Reset();
   game.hdr_params.Reset();
   game.object_motion.Reset();
   game.gtao = {};
   game.t2x_scene_uav.Reset();
   game.t2x_resolved = false;
   game.t2x_history = false;
   game.reset_sr = true;
   if (auto* const masks = MV::D3D11::GetState(std::get<ID3D11Device*>(data.device)))
      MV::D3D11::ReleaseSceneResources(*masks);
}

// The particles have no motion vectors: FSR and Luma TAA take the masks "WriteSRInputs" converts at the TAA. DLSS and XeSS don't need
// them.
bool UsesMasks(ID3D11Device* device)
{
   const auto provider = SR::GetActiveType(device);
   return ReactiveMask && (provider == SR::Type::Fsr3 || provider == SR::Type::Fsr4 || provider == SR::Type::LumaTaa);
}

void OnPresent(DeviceData& data, IDXGISwapChain*)
{
   auto& game = *data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   const bool enabled = Settings::IsEnabled();
   game.sr_active = enabled && CanUseSuperResolution() && SR::IsActive() && DB::HasShader(device, "SRTTR_SRInputs"_h) && DB::HasShader(device, "SRTTR_Exposure"_h);
   game.smaa = enabled && Settings::Get<bool>("SMAAEnable");
   game.t2x = game.smaa && !game.sr_active && HasCameraHook() && Settings::Get<bool>("SMAAT2x");
   game.xegtao = enabled && Settings::Get<bool>("XeGTAOEnable");

   // SMAA T2x needs both offsets of the 2x pattern. SR replaces the pattern.
   SetJitterIndexFix(enabled && (game.t2x || Settings::Get<bool>("FixNativeTAAJitter")));
   const int32_t jitter_mode = game.sr_active ? HALTON_JITTER_MODE : VANILLA_JITTER_MODE;
   if (auto* const mode = GetGameAddresses().jitter_mode; mode && *mode != jitter_mode)
      *mode = jitter_mode;

   // Any frame SR didn't draw (off, failed, no TAA dispatch) restarts its history at the next one
   game.reset_sr = !std::exchange(game.sr_drawn, false);
   game.temporal = data.HasPass(PassMarker::Taa);
   game.scene = data.HasPass(PassMarker::MainPostProcessing);
   game.t2x_history = std::exchange(game.t2x_resolved, false) && game.t2x;
   game.t2x_pending = false;
   game.depth.Reset();
   game.ssao_chain_ran = false;
   game.gtao_tried = false;
   if (auto* const masks = MV::D3D11::GetState(device))
      MV::D3D11::EndFrame(*masks, game.sr_active && UsesMasks(device));
   if (!game.xegtao || game.frame - game.gtao.last_frame > IDLE_RELEASE_FRAMES)
   {
      game.gtao = {};
      game.object_motion.Reset();
   }
   if (!game.t2x)
      game.t2x_scene_uav.Reset();
   ++game.frame;
}

ComPtr<ID3D11ShaderResourceView> Input(const Call& call, UINT slot)
{
   ComPtr<ID3D11ShaderResourceView> view;
   call.context->PSGetShaderResources(slot, 1, &view);
   return view;
}

ComPtr<ID3D11ShaderResourceView> ComputeInput(const Call& call, UINT slot)
{
   ComPtr<ID3D11ShaderResourceView> view;
   call.context->CSGetShaderResources(slot, 1, &view);
   return view;
}

ComPtr<ID3D11RenderTargetView> Target(const Call& call)
{
   ComPtr<ID3D11RenderTargetView> view;
   call.context->OMGetRenderTargets(1, &view, nullptr);
   return view;
}

ComPtr<ID3D11Resource> Resource(ID3D11View* view)
{
   ComPtr<ID3D11Resource> resource;
   if (view)
      view->GetResource(&resource);
   return resource;
}

D3D11_TEXTURE2D_DESC Describe(ID3D11Resource* resource)
{
   D3D11_TEXTURE2D_DESC desc{};
   ComPtr<ID3D11Texture2D> texture;
   if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture))))
      texture->GetDesc(&desc);
   return desc;
}

uint2 Size(ID3D11View* view)
{
   const auto desc = Describe(Resource(view).Get());
   return {desc.Width, desc.Height};
}

bool IsSceneDepth(ID3D11ShaderResourceView* view)
{
   if (!view)
      return false;
   D3D11_SHADER_RESOURCE_VIEW_DESC desc;
   view->GetDesc(&desc);
   return desc.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS && desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D;
}

auto Texture(const Call& call, uint64_t key, uint2 size, DXGI_FORMAT format, UINT bind = D3D11_BIND_UNORDERED_ACCESS)
{
   return DB::GetTexture(call.device, key, size.x, size.y, format, D3D11_BIND_SHADER_RESOURCE | bind);
}

// Null until the shader reload that lost them is over: checked before the game's own passes are replaced
bool HasShaders(ID3D11Device* device, std::initializer_list<uint64_t> shaders)
{
   return std::ranges::all_of(shaders, [device](uint64_t shader) { return DB::HasShader(device, shader); });
}

// One of Luma's compute passes. The output is bound before the inputs, which D3D11 would null while they alias a bound UAV, and nothing
// stays bound after it. The caller saves the state.
void Dispatch(const Call& call, uint64_t shader, std::initializer_list<ID3D11UnorderedAccessView*> outputs, std::initializer_list<ID3D11ShaderResourceView*> inputs, uint2 groups,
   const DB::CustomData& custom = {})
{
   constexpr UINT MAX_VIEWS = 5;
   ID3D11ShaderResourceView* const no_inputs[MAX_VIEWS] = {};
   ID3D11UnorderedAccessView* const no_outputs[MAX_VIEWS] = {};
   call.context->CSSetShaderResources(0, MAX_VIEWS, no_inputs);
   DB::BindShader(call.context, shader, custom);
   call.context->CSSetUnorderedAccessViews(0, UINT(outputs.size()), outputs.begin(), nullptr);
   call.context->CSSetShaderResources(0, UINT(inputs.size()), inputs.begin());
   call.context->Dispatch(groups.x, groups.y, 1);
   call.context->CSSetUnorderedAccessViews(0, UINT(outputs.size()), no_outputs, nullptr);
   call.context->CSSetShaderResources(0, MAX_VIEWS, no_inputs);
}

uint2 Groups(uint2 size, uint2 group = {8, 8})
{
   return {(size.x + group.x - 1) / group.x, (size.y + group.y - 1) / group.y};
}

DrawResult BlendedDraw(const Call& call)
{
   // The fog moves with the surfaces behind it, whose motion vectors are right: masked, everything it covers by half or more (the far
   // buildings) would lose its antialiasing and shake with the jitter
   if (call.hashes[size_t(ShaderStage::Pixel)] == FOG)
      return DrawResult::None;
   auto* const masks = MV::D3D11::GetState(call.context);
   return masks ? MV::D3D11::DrawMasks(*masks, call) : DrawResult::None;
}

// ---- Ambient occlusion ----

// XeGTAO's own objects at the SSAO texture's size, the depth pyramid's mips included (the database's textures have one)
bool CreateGtaoScratch(const Call& call, GtaoScratch& scratch, uint2 size)
{
   if (scratch.size == size)
      return true;
   scratch = {};
   const D3D11_TEXTURE2D_DESC desc = {.Width = size.x,
      .Height = size.y,
      .MipLevels = UINT(scratch.depth_mip_uavs.size()),
      .ArraySize = 1,
      .Format = DXGI_FORMAT_R32_FLOAT,
      .SampleDesc = {.Count = 1},
      .Usage = D3D11_USAGE_DEFAULT,
      .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
   ComPtr<ID3D11Texture2D> pyramid;
   bool created = SUCCEEDED(call.device->CreateTexture2D(&desc, nullptr, &pyramid)) && SUCCEEDED(call.device->CreateShaderResourceView(pyramid.Get(), nullptr, &scratch.depth_mips));
   for (UINT mip = 0; created && mip < desc.MipLevels; mip++)
   {
      const D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {.Format = desc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = {.MipSlice = mip}};
      created = SUCCEEDED(call.device->CreateUnorderedAccessView(pyramid.Get(), &uav_desc, &scratch.depth_mip_uavs[mip]));
   }
   const D3D11_SAMPLER_DESC sampler_desc = {.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT,
      .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
      .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
      .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
      .MaxAnisotropy = 1,
      .ComparisonFunc = D3D11_COMPARISON_NEVER,
      .MaxLOD = D3D11_FLOAT32_MAX};
   const D3D11_BUFFER_DESC params_desc = {.ByteWidth = AMBIENT_PARAMS_HISTORY_BYTES, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
   const D3D11_BUFFER_DESC weight_desc = {.ByteWidth = sizeof(Effects::XeGTAO::TemporalConstants), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
   created = created && SUCCEEDED(call.device->CreateSamplerState(&sampler_desc, &scratch.point_clamp)) &&
      SUCCEEDED(call.device->CreateBuffer(&params_desc, nullptr, &scratch.previous_ambient_params)) && SUCCEEDED(call.device->CreateBuffer(&weight_desc, nullptr, &scratch.history_weight));
   if (!created)
   {
      scratch = {};
      return false;
   }
   scratch.size = size;
   return true;
}

// XeGTAO right before the ambient draw, on its inputs (t0 depth, t1 view space normals, cb10 AMBIENT_PARAMS for this frame's projection).
// The last denoise writes the ambient's t2 (the game's SSAO texture) through a UAV. False, and the SSAO keeps its previous content, when
// an input, a shader or a texture is missing.
bool RunXeGTAO(const Call& call)
{
   auto& game = *call.device_data->game;
   if (call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !HasShaders(call.device, GTAO_SHADERS))
      return false;
   ComPtr<ID3D11DeviceContext1> context1;
   if (FAILED(call.context->QueryInterface(IID_PPV_ARGS(&context1))))
      return false;
   const auto depth = Input(call, 0), normals = Input(call, 1), ssao = Input(call, 2);
   ComPtr<ID3D11Buffer> ambient_params;
   UINT params_first = 0, params_count = 0;
   context1->PSGetConstantBuffers1(AMBIENT_PARAMS_SLOT, 1, &ambient_params, &params_first, &params_count);
   const uint2 size = Size(ssao.Get());
   if (!IsSceneDepth(depth.Get()) || !size.x || !size.y || Size(depth.Get()) != size || Size(normals.Get()) != size || !ambient_params)
      return false;

   auto& scratch = game.gtao;
   if (!CreateGtaoScratch(call, scratch, size))
      return false;
   scratch.last_frame = game.frame;
   // The vanilla final upsample writes the SSAO texture as a UAV, so it has the bind flag
   const auto ssao_texture = Resource(ssao.Get());
   if (Resource(scratch.ssao_uav.Get()) != ssao_texture)
   {
      scratch.ssao_uav.Reset();
      const D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {.Format = DXGI_FORMAT_R8_UNORM, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D};
      if (FAILED(call.device->CreateUnorderedAccessView(ssao_texture.Get(), &desc, &scratch.ssao_uav)))
         return false;
   }
   const auto working_a = Texture(call, "srttr_ao_a"_h, size, DXGI_FORMAT_R8G8_UNORM);
   const auto working_b = Texture(call, "srttr_ao_b"_h, size, DXGI_FORMAT_R8G8_UNORM);
   if (!working_a || !working_b)
      return false;

   // The noise only cycles when a temporal AA accumulated last frame (the ambient runs before this frame's TAA), otherwise it would boil.
   // SMAA T2x's two frame blend can't average it. The history runs with it, and needs AMBIENT_PARAMS' head in the bound range.
   const bool noise_cycles = game.temporal && !game.t2x;
   D3D11_BUFFER_DESC params_desc;
   ambient_params->GetDesc(&params_desc);
   const UINT params_offset = params_first * 16;
   bool use_history = noise_cycles && GtaoHistoryWeight > 0.f && DB::HasShader(call.device, "SRTTR_GTAO_Temporal"_h) && params_offset + AMBIENT_PARAMS_HISTORY_BYTES <= params_desc.ByteWidth;
   std::optional<DB::D3D11::Texture> history, previous;
   if (use_history)
   {
      constexpr uint64_t HISTORY[] = {"srttr_ao_history_a"_h, "srttr_ao_history_b"_h};
      history = Texture(call, HISTORY[game.frame & 1], size, DXGI_FORMAT_R16G16_FLOAT);
      previous = Texture(call, HISTORY[(game.frame & 1) ^ 1], size, DXGI_FORMAT_R16G16_FLOAT);
      use_history = history && previous;
   }
   // GT-VBAO falls back to XeGTAO's main pass when its shader is missing. Under the history it takes 1 slice, with Core's FAST noise.
   const bool gtvbao = Settings::Get<bool>("GTVBAOEnable") && DB::HasShader(call.device, "SRTTR_GTVBAO"_h);
   uint64_t main_pass = gtvbao ? "SRTTR_GTVBAO"_h : "SRTTR_GTAO_Main"_h;
   std::optional<DB::D3D11::Texture> fast_noise;
   if (gtvbao && use_history && DB::HasShader(call.device, "SRTTR_GTVBAO_Temporal"_h))
   {
      fast_noise = DB::FindTexture(call.device, "fast_noise"_h);
      if (fast_noise)
         main_pass = "SRTTR_GTVBAO_Temporal"_h;
   }
   // Without the TAA's last t3 at this size the history follows the camera everywhere
   ID3D11ShaderResourceView* const object_motion = Size(game.object_motion.Get()) == size ? game.object_motion.Get() : nullptr;

   const DB::CustomData custom = {noise_cycles ? game.frame % 64 : 0, uint32_t(GtaoDebugView), gtvbao ? GtvbaoFinalValuePower : GtaoFinalValuePower, GtaoRadiusOverride};
   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, stack);
   context1->CSSetConstantBuffers1(AMBIENT_PARAMS_SLOT, 1, ambient_params.GetAddressOf(), &params_first, &params_count);
   call.context->CSSetSamplers(0, 1, scratch.point_clamp.GetAddressOf());
   const auto& mips = scratch.depth_mip_uavs;
   Dispatch(call, "SRTTR_GTAO_Prefilter"_h, {mips[0].Get(), mips[1].Get(), mips[2].Get(), mips[3].Get(), mips[4].Get()}, {depth.Get()}, Groups(size, {16, 16}), custom);
   Dispatch(call, main_pass, {working_a->uav.Get()}, {scratch.depth_mips.Get(), normals.Get(), nullptr, nullptr, fast_noise ? fast_noise->srv.Get() : nullptr}, Groups(size), custom);
   const DB::D3D11::Texture* source = &*working_a;
   const DB::D3D11::Texture* target = &*working_b;
   if (use_history)
   {
      // Restarted after a gap, and with the upscaler's own history
      const bool valid = scratch.history_frame + 1 == game.frame && !history->created && !previous->created && !(game.sr_active && game.reset_sr);
      // Luma_SRTTR_XeGTAO.hlsl reprojects on its own, from AMBIENT_PARAMS
      const Effects::XeGTAO::TemporalConstants constants = {.history_weight = valid ? GtaoHistoryWeight : 0.f};
      call.context->UpdateSubresource(scratch.history_weight.Get(), 0, nullptr, &constants, 0, 0);
      call.context->CSSetConstantBuffers(PREVIOUS_AMBIENT_PARAMS_SLOT, 1, scratch.previous_ambient_params.GetAddressOf());
      call.context->CSSetConstantBuffers(HISTORY_WEIGHT_SLOT, 1, scratch.history_weight.GetAddressOf());
      Dispatch(call, "SRTTR_GTAO_Temporal"_h, {target->uav.Get(), history->uav.Get()}, {source->srv.Get(), previous->srv.Get(), object_motion, depth.Get()}, Groups(size), custom);
      // This frame's camera becomes the next history's previous one, after the dispatch that read the buffer
      const D3D11_BOX box = {.left = params_offset, .top = 0, .front = 0, .right = params_offset + AMBIENT_PARAMS_HISTORY_BYTES, .bottom = 1, .back = 1};
      call.context->CopySubresourceRegion(scratch.previous_ambient_params.Get(), 0, 0, 0, 0, ambient_params.Get(), 0, &box);
      scratch.history_frame = game.frame;
      std::swap(source, target);
   }
   // XeGTAO denoises once under the history, as Intel's XeGTAO.h advises with TAA. GT-VBAO keeps both passes: its bitmask noise is coarser.
   if (!use_history || gtvbao)
   {
      Dispatch(call, "SRTTR_GTAO_Denoise"_h, {target->uav.Get()}, {source->srv.Get()}, Groups(size, {16, 8}), custom);
      std::swap(source, target);
   }
   Dispatch(call, "SRTTR_GTAO_Apply"_h, {scratch.ssao_uav.Get()}, {source->srv.Get()}, Groups(size, {16, 8}), custom);
   Draw::D3D11::Restore(call.context, stack);

   // Binding the SSAO as a UAV unbound it from the ambient's t2
   ID3D11ShaderResourceView* const inputs[] = {depth.Get(), normals.Get(), ssao.Get()};
   call.context->PSSetShaderResources(0, UINT(std::size(inputs)), inputs);
   return true;
}

DrawResult Ambient(const Call& call)
{
   auto& game = *call.device_data->game;
   if (auto* const masks = MV::D3D11::GetState(call.context))
      MV::D3D11::OpenMaskScene(*masks);
   // Once per frame, and only when the game's SSAO is on
   if (game.xegtao && game.ssao_chain_ran && !std::exchange(game.gtao_tried, true))
      game.gtao_succeeded = RunXeGTAO(call);
   if (game.smaa)
      game.depth = Input(call, 0);
   return DrawResult::None;
}

// XeGTAO writes the chain's only output at the ambient draw: while it works, the chain is skipped. Not when a shader reload would leave
// the previous frame's occlusion.
DrawResult Ssao(const Call& call)
{
   auto& game = *call.device_data->game;
   if (call.hashes[size_t(ShaderStage::Compute)] == SSAO_PREPARE_1)
      game.ssao_chain_ran = true;
   return game.xegtao && game.gtao_succeeded && HasShaders(call.device, GTAO_SHADERS) ? DrawResult::Skip : DrawResult::None;
}

// ---- Anti-aliasing ----

// SharpU keeps the triangular areas for patterns 3 and 12 (1.0's SMAA_SMOOTH_U_SHAPES 0). Edge detection works on gamma code, the
// neighborhood blending filters in linear light.
constexpr Effects::SMAA::Options SMAA_OPTIONS = {.area_texture = Effects::SMAA::AreaTexture::SharpU, .gamma_encoded = true};

// SMAA's predication from this frame's scene depth. Null, for a plain ULTRA, when the depth or the pass is missing.
ComPtr<ID3D11ShaderResourceView> DrawPredication(const Call& call, uint2 size)
{
   const auto& depth = call.device_data->game->depth;
   if (!IsSceneDepth(depth.Get()) || Size(depth.Get()) != size || !DB::HasShader(call.device, "SRTTR_SMAAPredication"_h))
      return {};
   const auto edges = Texture(call, "srttr_predication"_h, size, DXGI_FORMAT_R16_FLOAT);
   if (!edges)
      return {};
   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   // An attached DSV would silently null the depth SRV
   stack.mask.targets = true;
   Draw::D3D11::Save(call.context, stack);
   call.context->OMSetRenderTargets(0, nullptr, nullptr);
   Dispatch(call, "SRTTR_SMAAPredication"_h, {edges->uav.Get()}, {depth.Get()}, Groups(size));
   Draw::D3D11::Restore(call.context, stack);
   return edges->srv;
}

DrawResult Fxaa(const Call& call)
{
   if (!call.device_data->game->smaa)
      return DrawResult::None;
   const auto source = Input(call, 0);
   const auto target = Target(call);
   const auto size = Size(source.Get());
   if (!size.x || !size.y || size != Size(target.Get()))
      return DrawResult::None;
   return Effects::SMAA::D3D11::Draw(call.context, source.Get(), target.Get(), SMAA_OPTIONS, nullptr, DrawPredication(call, size).Get()) ? DrawResult::Replaced : DrawResult::None;
}

// SMAA T2x in place of the game's TAA, on the scene right before the first of the bloom prefilter and the tonemap reads it (both have
// HDR_PARAMS at cb10): the scene encoded for SMAA (exposed, compressed, gamma), SMAA into this frame's T2x target, the resolve, then the
// decode over the scene. The bloom threshold then sees an antialiased frame, as after the game's TAA.
void DrawT2xOnScene(const Call& call, UINT scene_slot, UINT luminance_slot)
{
   auto& game = *call.device_data->game;
   const auto scene = ComputeInput(call, scene_slot), luminance = ComputeInput(call, luminance_slot);
   const auto velocity = DB::FindTexture(call.device, "srttr_velocity"_h);
   const auto size = Size(scene.Get());
   if (!luminance || !velocity || !size.x || Size(velocity->srv.Get()) != size || !HasShaders(call.device, T2X_SHADERS))
      return;
   const auto scene_texture = Resource(scene.Get());
   if (Resource(game.t2x_scene_uav.Get()) != scene_texture)
   {
      game.t2x_scene_uav.Reset();
      if (FAILED(call.device->CreateUnorderedAccessView(scene_texture.Get(), nullptr, &game.t2x_scene_uav)))
         return;
   }
   const auto encoded = Texture(call, "srttr_encoded"_h, size, DXGI_FORMAT_R16G16B16A16_FLOAT);
   const auto resolved = Texture(call, "srttr_resolved"_h, size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET);
   if (!encoded || !resolved)
      return;

   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, stack);
   // The game's own bindings, the scene among them, would alias what is bound next
   ID3D11UnorderedAccessView* const no_outputs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
   ID3D11ShaderResourceView* const no_inputs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
   call.context->CSSetUnorderedAccessViews(0, UINT(std::size(no_outputs)), no_outputs, nullptr);
   call.context->CSSetShaderResources(0, UINT(std::size(no_inputs)), no_inputs);
   Dispatch(call, "SRTTR_SceneEncode"_h, {encoded->uav.Get()}, {luminance.Get(), scene.Get()}, Groups(size));
   const auto predication = DrawPredication(call, size);
   game.t2x_resolved = Effects::SMAA::D3D11::DrawT2x(call.context, encoded->srv.Get(), resolved->rtv.Get(),
      {.velocity = velocity->srv.Get(), .subsample = game.t2x_subsample, .history_valid = game.t2x_history}, SMAA_OPTIONS, nullptr, predication.Get());
   // SMAA 1x when T2x's frames can't be created: the game's TAA is already replaced
   if (game.t2x_resolved || Effects::SMAA::D3D11::Draw(call.context, encoded->srv.Get(), resolved->rtv.Get(), SMAA_OPTIONS, nullptr, predication.Get()))
      Dispatch(call, "SRTTR_SceneDecode"_h, {game.t2x_scene_uav.Get()}, {luminance.Get(), resolved->srv.Get(), encoded->srv.Get()}, Groups(size));
   Draw::D3D11::Restore(call.context, stack);
}

// The motion vectors SR and SMAA T2x read, FSR 3's depth copy and the masks, from the TAA dispatch's own t1, t3 and cb10 (TAA_PARAMS,
// its D3D11.1 range included). The caller saves the state.
void WriteSRInputs(const Call& call, const DB::D3D11::Texture& vectors, const DB::D3D11::Texture* depth_copy, const MV::D3D11::State* masks, uint2 size)
{
   constexpr UINT MASK_INPUT_SLOT = 5;
   DB::BindShader(call.context, "SRTTR_SRInputs"_h, {masks ? 1u : 0u, 0, ReactiveScale, ReactiveThreshold});
   ID3D11UnorderedAccessView* const outputs[] = {
      vectors.uav.Get(), depth_copy ? depth_copy->uav.Get() : nullptr, masks ? masks->reactive_uav.Get() : nullptr, masks ? masks->transparency_uav.Get() : nullptr};
   ID3D11ShaderResourceView* const mask_input = masks ? masks->reactive_target_srv.Get() : nullptr;
   call.context->CSSetUnorderedAccessViews(0, UINT(std::size(outputs)), outputs, nullptr);
   call.context->CSSetShaderResources(MASK_INPUT_SLOT, 1, &mask_input);
   const auto groups = Groups(size);
   call.context->Dispatch(groups.x, groups.y, 1);
   ID3D11UnorderedAccessView* const no_outputs[std::size(outputs)] = {};
   ID3D11ShaderResourceView* const no_input = nullptr;
   call.context->CSSetUnorderedAccessViews(0, UINT(std::size(no_outputs)), no_outputs, nullptr);
   call.context->CSSetShaderResources(MASK_INPUT_SLOT, 1, &no_input);
}

// The luminance measure, right before the TAA, writes LuminanceOutput (u1) with the tonemap's HDR_PARAMS (cb10). The TAA has neither, so
// they are kept for "WriteExposure", which uses the last ones in a frame without the measure.
DrawResult MeasureLuminance(const Call& call)
{
   auto& game = *call.device_data->game;
   ComPtr<ID3D11DeviceContext1> context1;
   if (!game.sr_active || call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || FAILED(call.context->QueryInterface(IID_PPV_ARGS(&context1))))
      return DrawResult::None;
   ComPtr<ID3D11UnorderedAccessView> output;
   call.context->CSGetUnorderedAccessViews(1, 1, &output);
   const auto buffer = Resource(output.Get());
   if (buffer && Resource(game.luminance.Get()) != buffer)
   {
      game.luminance.Reset();
      call.device->CreateShaderResourceView(buffer.Get(), nullptr, &game.luminance);
   }
   ComPtr<ID3D11Buffer> params;
   UINT first = 0, count = 0;
   context1->CSGetConstantBuffers1(HDR_PARAMS_SLOT, 1, &params, &first, &count);
   if (!params)
      return DrawResult::None;
   D3D11_BUFFER_DESC desc;
   params->GetDesc(&desc);
   constexpr D3D11_BUFFER_DESC HEAD_DESC = {.ByteWidth = HDR_PARAMS_HEAD_BYTES, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
   if (first * 16 + HDR_PARAMS_HEAD_BYTES > desc.ByteWidth || (!game.hdr_params && FAILED(call.device->CreateBuffer(&HEAD_DESC, nullptr, &game.hdr_params))))
      return DrawResult::None;
   const D3D11_BOX box = {.left = first * 16, .top = 0, .front = 0, .right = first * 16 + HDR_PARAMS_HEAD_BYTES, .bottom = 1, .back = 1};
   call.context->CopySubresourceRegion(game.hdr_params.Get(), 0, 0, 0, 0, params.Get(), 0, &box);
   return DrawResult::None;
}

// The exposure the tonemap will apply to the scene the upscaler reads, for all of them. The caller saves the state, and has unbound
// LuminanceOutput's UAV ("WriteSRInputs").
void WriteExposure(const Call& call, const DB::D3D11::Texture& exposure)
{
   call.context->CSSetConstantBuffers(HDR_PARAMS_SLOT, 1, call.device_data->game->hdr_params.GetAddressOf());
   Dispatch(call, "SRTTR_Exposure"_h, {exposure.uav.Get()}, {call.device_data->game->luminance.Get()}, {1, 1});
}

bool DrawSuperResolution(const Call& call, ID3D11Resource* color, ID3D11Resource* depth, ID3D11UnorderedAccessView* target, const DB::D3D11::Texture& vectors, uint2 size)
{
   auto& game = *call.device_data->game;
   const auto provider = SR::GetActiveType(call.device);
   // FSR 3 has no D24S8 input. FSR 4 handles the conversion in Core.
   const auto depth_copy = provider == SR::Type::Fsr3 ? Texture(call, "srttr_depth"_h, size, DXGI_FORMAT_R32_FLOAT) : std::nullopt;
   const auto exposure = Texture(call, "srttr_exposure"_h, {1, 1}, DXGI_FORMAT_R32_FLOAT);
   D3D11_UNORDERED_ACCESS_VIEW_DESC target_desc;
   target->GetDesc(&target_desc);
   // A stable output even when the game alternates its TAA targets (DLSS Best Practices OUT-4)
   const auto output = Texture(call, "srttr_output"_h, size, target_desc.Format);
   // The game's TAA runs instead: never an upscaler with its own auto exposure
   if ((provider == SR::Type::Fsr3 && !depth_copy) || !exposure || !output || !DB::HasShader(call.device, "SRTTR_Exposure"_h))
      return false;
   // Written every frame while used: an input that comes and goes restarts the upscaler
   auto* masks = UsesMasks(call.device) ? MV::D3D11::GetState(call.context) : nullptr;
   if (masks && !MV::D3D11::PrepareMasks(*masks, Resource(target).Get()))
      masks = nullptr;
   WriteSRInputs(call, vectors, depth_copy ? &*depth_copy : nullptr, masks, size);
   WriteExposure(call, *exposure);

   DB::TagResource(call.context, DB::Scene::DEPTH, depth_copy ? depth_copy->resource.Get() : depth);
   DB::TagResource(call.context, DB::Scene::MOTION_VECTORS, vectors.resource.Get());
   DB::TagResource(call.context, DB::Sr::COLOR, color);
   DB::TagResource(call.context, DB::Sr::OUTPUT, output->resource.Get());
   DB::TagResource(call.context, DB::Sr::EXPOSURE, exposure->resource.Get());
   if (masks)
   {
      DB::TagResource(call.context, DB::Sr::REACTIVE, masks->reactive.Get());
      DB::TagResource(call.context, DB::Sr::TRANSPARENCY, masks->transparency.Get());
   }
   const auto& built = last_built_camera;
   Camera camera{};
   // Projection jitter (NDC, y up) to the sample offset in pixels (y down)
   camera.jitter_pixels = {-0.5f * built.jitter_x * float(size.x), 0.5f * built.jitter_y * float(size.y)};
   camera.vert_fov = built.projection_y_scale > 0.f ? 2.f * std::atan(1.f / built.projection_y_scale) : 1.04719755f; // FSR fails without it
   if (built.near_plane > 0.f && built.far_plane > built.near_plane)
   {
      camera.near_plane = built.near_plane;
      camera.far_plane = built.far_plane;
   }
   call.device_data->SetCamera(camera);
   if (!SR::Draw(call.context, {.output_size = size, .render_size = size, .reset = game.reset_sr || output->created || vectors.created}))
      return false;
   call.context->CopyResource(Resource(target).Get(), output->resource.Get());
   return true;
}

// The game's TAA (t0 color, t1 depth, t3 motion vectors, u0 output), replaced by SR, or under SMAA T2x by a copy of its input: T2x then
// draws right before the bloom (see "DrawT2xOnScene"). Either way the game's TAA history isn't updated: it's only read again once off.
DrawResult Taa(const Call& call)
{
   auto& game = *call.device_data->game;
   call.device_data->MarkPass(PassMarker::Taa);
   if (auto* const masks = MV::D3D11::GetState(call.context))
   {
      masks->scene_open = false;
      masks->scene_done = true;
   }
   // The next frame's AO history reads RT3 at the ambient, once its G-buffer pass has rewritten it
   const auto motion = ComputeInput(call, 3);
   game.object_motion = game.xegtao ? motion : nullptr;
   if ((!game.sr_active && !game.t2x) || !last_built_camera.valid || call.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !DB::HasShader(call.device, "SRTTR_SRInputs"_h))
      return DrawResult::None;
   // T2x replaces the TAA only if it can draw before the bloom
   if (game.t2x && !HasShaders(call.device, T2X_SHADERS))
      return DrawResult::None;

   const auto color = ComputeInput(call, 0), depth = ComputeInput(call, 1);
   ComPtr<ID3D11UnorderedAccessView> target;
   call.context->CSGetUnorderedAccessViews(0, 1, &target);
   const auto size = Size(target.Get());
   if (!size.x || !size.y || Size(color.Get()) != size || Size(depth.Get()) != size || Size(motion.Get()) != size)
      return DrawResult::None;
   const auto source_texture = Resource(color.Get()), target_texture = Resource(target.Get());
   if (game.t2x && Describe(source_texture.Get()).Format != Describe(target_texture.Get()).Format)
      return DrawResult::None;
   // fp16 keeps the object motion's precision (RT3 is R16G16_UNORM: 1/257 pixel steps) up to 8 pixels of motion, and is finer below
   const auto vectors = Texture(call, "srttr_velocity"_h, size, DXGI_FORMAT_R16G16_FLOAT);
   if (!vectors)
      return DrawResult::None;

   Draw::D3D11::StateStack stack{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(call.context, stack);
   if (game.sr_active)
   {
      game.sr_drawn = DrawSuperResolution(call, source_texture.Get(), Resource(depth.Get()).Get(), target.Get(), *vectors, size);
      Draw::D3D11::Restore(call.context, stack);
      return game.sr_drawn ? DrawResult::Replaced : DrawResult::None;
   }
   WriteSRInputs(call, *vectors, nullptr, nullptr, size);
   Draw::D3D11::Restore(call.context, stack);
   call.context->CopyResource(target_texture.Get(), source_texture.Get());
   // The 2x pattern shifts the image by a quarter pixel diagonally: SMAA's subsample index 1 for the negative shift (y down), 2 for the
   // positive one, 0 without jitter (the game's TAA gate)
   const float jitter = last_built_camera.jitter_x;
   game.t2x_subsample = jitter < 0.f ? 1.f : (jitter > 0.f ? 2.f : 0.f);
   game.t2x_pending = true;
   return DrawResult::Replaced;
}

DrawResult BloomPrefilter(const Call& call)
{
   if (std::exchange(call.device_data->game->t2x_pending, false))
      DrawT2xOnScene(call, 1, 0);
   return DrawResult::None;
}

// Runs in every frame with a scene, whatever the anti-aliasing setting
DrawResult Tonemap(const Call& call)
{
   call.device_data->MarkPass(PassMarker::MainPostProcessing);
   if (std::exchange(call.device_data->game->t2x_pending, false))
   {
      DrawT2xOnScene(call, 0, 2);
      // Luma's own passes bound shaders, so Core no longer binds this variant's requests by itself
      Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   }
   return DrawResult::None;
}

DrawResult Video(const Call& call)
{
   // Menu videos draw into the RGBA8 GUI layer, which can't hold AutoHDR highlights
   const auto target = Target(call);
   D3D11_RENDER_TARGET_VIEW_DESC desc{};
   if (target)
      target->GetDesc(&desc);
   call.device_data->game->swapchain_target = desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
   return DrawResult::None;
}

// ---- Settings ----

using Resources::LumaCBuffers::cb_luma_global_settings;
using Settings::Range;
using Settings::Setting;
using Settings::Sources::Binding;

constexpr std::string_view QUALITY[] = {"Low", "Medium", "High", "Very High", "Ultra"};
#if DEVELOPMENT
constexpr std::string_view DEBUG_VIEWS[] = {"Off", "Depth gradient", "Normals", "AO x8", "Edges"};
#endif

// For what lasts a session
Settings::Value KeepDefault(const Setting& setting, const Settings::Value&)
{
   return setting.default_value;
}

const Setting SETTINGS[] = {
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces the game's FXAA with SMAA (only active when in-game Anti-Aliasing is set to FXAA; with TAA, see SMAA T2x).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .live = true,
   },
   {
      .key = "SMAAT2x",
      .label = "SMAA T2x",
      .tooltip = "Replaces the game's TAA with SMAA T2x (smoother edges and less shimmering, by blending each frame with the previous one; requires Anti-Aliasing set to TAA in the game's display settings).\nCan look slightly softer in motion. Needs SMAA Enable. Not used with DLSS/FSR/XeSS or Luma TAA.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = false,
      .live = true,
   },
   {
      .key = "RCASSharpness",
      .label = "RCAS Sharpness",
      .tooltip = "Sharpening applied on top of anti-aliasing (0 = off). Replaces the game's Sharpen setting.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.RCASSharpness},
      .live = true,
   },
#if DEVELOPMENT
   {
      .key = "ReactiveMask",
      .label = "Reactive Mask",
      .tooltip = "FSR's and Luma TAA's reactive and transparency & composition masks from the particles (blended draws without\na depth test between the lighting and the TAA). Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&ReactiveMask},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveScale",
      .label = "Reactive Scale",
      .tooltip = "The blended draws' reactivity, scaled. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.f, 4.f},
      .format = "%.2f",
      .source = Binding{&ReactiveScale},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "ReactiveThreshold",
      .label = "Reactive Threshold",
      .tooltip = "Scaled reactivity under it is 0, over it 0.9 (AMD's binary mask; AMD 0.2, default 0.5: lower makes static glows shake).\n0: the scaled reactivity itself. Not saved.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Development,
      .default_value = 0.5f,
      .range = Range{0.f, 1.f},
      .format = "%.2f",
      .source = Binding{&ReactiveThreshold},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
   {
      .key = "HDRTonemap",
      .label = "HDR Tonemap",
      .tooltip = "Disable to compare with the vanilla SDR curve.",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.HDRTonemap},
      .live = true,
   },
   {
      .key = "Exposure",
      .label = "Exposure",
      .tooltip = "Overall image brightness (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Exposure},
      .live = true,
   },
   {
      .key = "Contrast",
      .label = "Contrast",
      .tooltip = "Overall image contrast, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Contrast},
      .live = true,
   },
   {
      .key = "Saturation",
      .label = "Saturation",
      .tooltip = "Color saturation, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Saturation},
      .live = true,
   },
   {
      .key = "HighlightsDesaturation",
      .label = "Highlights Desaturation",
      .tooltip = "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.HighlightsDesaturation},
      .live = true,
   },
   {
      .key = "ColorGradingIntensity",
      .label = "Color Grading Intensity",
      .tooltip = "Strength of the game's own color grading (1 = vanilla, 0 = neutral).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.ColorGradingIntensity},
      .live = true,
   },
   {
      .key = "BloomIntensity",
      .label = "Bloom Intensity",
      .tooltip = "Bloom strength (1 = vanilla, 0 = none).",
      .category = "Bloom",
      .game_table = "Bloom",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.BloomIntensity},
      .live = true,
   },
   {
      .key = "XeGTAOEnable",
      .label = "XeGTAO Enable",
      .tooltip = "Replaces the game's SSAO with XeGTAO (cleaner, more accurate ambient occlusion; requires Ambient Occlusion enabled in the game's display settings).",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = true,
      .live = true,
   },
   {
      .key = "XeGTAOQuality",
      .label = "XeGTAO Quality",
      .tooltip = "How many directions XeGTAO samples (higher = cleaner, slower). GT-VBAO has its own fixed count.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = 3,
      .enum_labels = QUALITY,
      .source = Binding{&cb_luma_global_settings.GameSettings.XeGTAOQuality},
      .live = true,
   },
   {
      .key = "GTVBAOEnable",
      .label = "GT-VBAO Enable",
      .tooltip = "Replaces XeGTAO's occlusion with GT-VBAO (less dark halo around thin objects). Needs XeGTAO Enable.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .default_value = false,
      .live = true,
   },
#if DEVELOPMENT || TEST
   {
      .key = "GTAOFinalValuePower",
      .label = "GTAO Final Value Power",
      .tooltip = "Midtone darkness of the occlusion (1.2 = default: ~1x the vanilla SSAO in plain scenes, ~1.45x where normal maps add detail; 2.2 = Intel default). Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Test,
      .default_value = 1.2f,
      .range = Range{0.3f, 4.5f},
      .format = "%.2f",
      .source = Binding{&GtaoFinalValuePower},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "GTVBAOFinalValuePower",
      .label = "GT-VBAO Final Value Power",
      .tooltip = "GT-VBAO's darkness dial, in place of the one above while GT-VBAO Enable is on. Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Test,
      .default_value = 0.6f,
      .range = Range{0.3f, 4.5f},
      .format = "%.2f",
      .source = Binding{&GtvbaoFinalValuePower},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "GTAORadiusOverride",
      .label = "GTAO Radius Override",
      .tooltip = "Radius in metres at 8 m view depth, scaled with depth (0 = the shader's EFFECT_RADIUS). Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Test,
      .default_value = 0.f,
      .range = Range{0.f, 5.f},
      .format = "%.2f",
      .source = Binding{&GtaoRadiusOverride},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "GTAOHistoryWeight",
      .label = "GTAO History Weight",
      .tooltip = "How much of the previous frames' occlusion is kept while a temporal AA runs (TAA, DLAA, FSR, XeSS, Luma TAA).\n0 = off (two denoise passes instead). Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Test,
      .default_value = 0.9f,
      .range = Range{0.f, 0.98f},
      .format = "%.2f",
      .source = Binding{&GtaoHistoryWeight},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
#if DEVELOPMENT
   {
      .key = "GTAODebugView",
      .label = "GTAO Debug View",
      .tooltip = "Written to the game's SSAO texture, so it shows through the ambient light. Not saved.",
      .category = "Ambient Occlusion",
      .game_table = "AmbientOcclusion",
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = DEBUG_VIEWS,
      .source = Binding{&GtaoDebugView},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
   {
      .key = "VignetteIntensity",
      .label = "Vignette Intensity",
      .tooltip = "Scales the game's vignette darkening (1 = vanilla, 0 = none).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.VignetteIntensity},
      .live = true,
   },
   {
      .key = "FilmGrainIntensity",
      .label = "Film Grain Intensity",
      .tooltip = "Scales the game's film grain (1 = vanilla, 0 = off).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.FilmGrainIntensity},
      .live = true,
   },
   {
      .key = "VideoAutoHDREnable",
      .label = "Video AutoHDR",
      .tooltip = "Adds HDR highlights to pre-rendered videos (HDR only).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDREnable},
      .live = true,
   },
   {
      .key = "VideoAutoHDRBoost",
      .label = "Video HDR Boost",
      .tooltip = "Video highlight strength (0 = off).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 0.5f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDRBoost},
      .live = true,
   },
   {
      .key = "Dithering",
      .label = "Dithering",
      .tooltip = "Reduces gradient banding.",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.Dithering},
      .live = true,
   },
   {
      .key = "HideGameplayUI",
      .label = "Hide Gameplay UI",
      .tooltip = "Disables the in-game UI.",
      .category = "UI",
      .game_table = "UI",
      .default_value = false,
      .source = Binding{&cb_luma_global_settings.GameSettings.HideGameplayUI},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "FixNativeTAAJitter",
      .label = "Fix Native TAA Jitter",
      .tooltip = "The game's TAA only uses half of the detail it was designed to gather over frames. This fixes it, for a sharper, steadier image.\nDLAA, FSR, XeSS and Luma TAA always use their own fix, SMAA T2x always uses this one.",
      .category = "Fixes",
      .game_table = "Fixes",
      .default_value = true,
      .live = true,
   },
};

using Reason = std::optional<std::string>;

Reason RequiresCameraHook()
{
   return HasCameraHook() ? Reason() : "Unsupported game executable version.";
}

Reason SuperResolutionDisabled()
{
   return CanUseSuperResolution() ? Reason() : "Unsupported game executable version: Super Resolution can't engage.";
}

Reason T2xDisabled()
{
   if (!Settings::Get<bool>("SMAAEnable"))
      return "Enable SMAA first.";
   if (CanUseSuperResolution() && SR::IsActive())
      return "Super Resolution replaces SMAA T2x.";
   return RequiresCameraHook();
}

Reason RequiresXeGTAO()
{
   return Settings::Get<bool>("XeGTAOEnable") ? Reason() : "Enable XeGTAO first.";
}

Reason QualityDisabled()
{
   if (auto reason = RequiresXeGTAO())
      return reason;
   return Settings::Get<bool>("GTVBAOEnable") ? "Not used by GT-VBAO." : Reason();
}

Reason VideoBoostDisabled()
{
   return Settings::Get<bool>("VideoAutoHDREnable") ? Reason() : "Enable Video AutoHDR first.";
}

Reason JitterFixDisabled()
{
   if (CanUseSuperResolution() && SR::IsActive())
      return "Super Resolution uses its own jitter.";
   if (Settings::Get<bool>("SMAAT2x") && !T2xDisabled())
      return "Always on with SMAA T2x.";
   return RequiresCameraHook();
}

const Settings::Compatibility::Rule RULES[] = {
   {.id = "srttr_sr", .setting = SR::Keys::SR_PROVIDER.key, .check = SuperResolutionDisabled},
   {.id = "srttr_t2x", .setting = "SMAAT2x", .check = T2xDisabled},
   {.id = "srttr_quality", .setting = "XeGTAOQuality", .check = QualityDisabled},
   {.id = "srttr_gtvbao", .setting = "GTVBAOEnable", .check = RequiresXeGTAO},
   {.id = "srttr_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
   {.id = "srttr_jitter", .setting = "FixNativeTAAJitter", .check = JitterFixDisabled},
};

void DrawSettings(DeviceData& data)
{
   // A frame with a scene but no TAA pass: the in-game Anti-Aliasing is FXAA or off
   const auto& game = *data.game;
   if (game.scene && !game.temporal && (game.sr_active || game.t2x))
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "DLAA, FSR, XeSS, Luma TAA and SMAA T2x need Anti-Aliasing set to TAA in the game's display settings.");
}

#if DEVELOPMENT
void DrawDevelopment(DeviceData& data)
{
   const auto& game = *data.game;
   const auto* const mode = GetGameAddresses().jitter_mode;
   const auto& camera = last_built_camera;
   UI::Widgets::Property("TAA jitter mode", mode ? std::format("{} (1 = 2x, 3 = Halton)", *mode) : "Unsupported executable");
   UI::Widgets::Property("Camera", std::format("jitter {:.6f} {:.6f} NDC, near {:.3f}, far {:.1f}", camera.jitter_x, camera.jitter_y, camera.near_plane, camera.far_plane));
   UI::Widgets::Property("Last frame", std::format("scene {}, TAA pass {}, XeGTAO {}, T2x history {}", game.scene, game.temporal, game.gtao_succeeded, game.t2x_history));
   if (const auto* const masks = MV::D3D11::GetState(std::get<ID3D11Device*>(data.device)))
   {
      const auto& stats = masks->last_stats;
      UI::Widgets::Property("Reactive masks", std::format("draws {}, depth tested skips {}, unpatched {}", stats.reactive_draws, stats.rejected[size_t(MV::Reject::DepthTest)], stats.rejected[size_t(MV::Reject::Shaders)]));
   }
}
#endif

void UpdateInstanceData(CB::LumaInstanceData& data, const Game::GameDeviceData* game, const Resolutions&)
{
   data.GameData.SwapchainTarget = game && game->swapchain_target ? 1.f : 0.f;
}

constexpr std::string_view DESCRIPTION =
   "Luma for \"Saints Row: The Third Remastered\" is developed by DristoforColumb and is open source and free.\n"
   "It adds HDR, replaces the game's TAA with DLAA, FSR 3/4 or XeSS native anti-aliasing, Luma TAA or SMAA T2x, its FXAA with SMAA and its SSAO with XeGTAO or GT-VBAO, plus 16x anisotropic filtering and a fix for the game's TAA jitter.\n"
   "Set Anti-Aliasing in the game's display settings to TAA for DLAA, FSR, XeSS, Luma TAA and SMAA T2x, or to FXAA for SMAA, and enable Ambient Occlusion for XeGTAO.\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.\n"
   "If you enjoy it, consider donating.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "MacLeod-Boynton hue emulation (RenoDX)", "SMAA (Iryoku)", "XeGTAO (Intel)", "GT-VBAO (Mirko Salm)", "AMD FidelityFX (RCAS + FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS"};
constexpr Game::Link LINKS[] = {{"Buy DristoforColumb a Coffee on ko-fi", "https://ko-fi.com/dristoforcolumb"}, {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "2.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS});
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);

   Shaders::Files::AddRedirect("Compose", COMPOSE);
   Shaders::Files::AddRedirect("ComposeGUI", COMPOSE_GUI);
   using Define = std::pair<std::string_view, std::string_view>;
   constexpr Define TEMPORAL_GTVBAO[] = {{"GTVBAO_SLICE_COUNT", "1.0"}, {"GTVBAO_FAST_NOISE", "1"}};
   constexpr Define NO_FINAL_APPLY[] = {{"XE_GTAO_FINAL_APPLY", "0"}};
   constexpr Define FINAL_APPLY[] = {{"XE_GTAO_FINAL_APPLY", "1"}};
   const Shaders::Files::CustomShader custom_shaders[] = {
      {.name = "SRTTR_SceneEncode", .file = "Luma_SRTTR_SMAAT2xScene.hlsl", .target = "cs_5_0", .entry = "encode_cs"},
      {.name = "SRTTR_SceneDecode", .file = "Luma_SRTTR_SMAAT2xScene.hlsl", .target = "cs_5_0", .entry = "decode_cs"},
      {.name = "SRTTR_GTAO_Prefilter", .file = "Luma_SRTTR_XeGTAO.hlsl", .target = "cs_5_0", .entry = "prefilter_depths16x16_cs"},
      {.name = "SRTTR_GTAO_Main", .file = "Luma_SRTTR_XeGTAO.hlsl", .target = "cs_5_0", .entry = "main_pass_cs"},
      {.name = "SRTTR_GTVBAO", .file = "Luma_SRTTR_XeGTAO.hlsl", .target = "cs_5_0", .entry = "gtvbao_main_pass_cs"},
      {.name = "SRTTR_GTVBAO_Temporal", .file = "Luma_SRTTR_XeGTAO.hlsl", .target = "cs_5_0", .entry = "gtvbao_main_pass_cs", .defines = TEMPORAL_GTVBAO},
      {.name = "SRTTR_GTAO_Temporal", .file = "Luma_SRTTR_XeGTAO.hlsl", .target = "cs_5_0", .entry = "temporal_pass_cs"},
      {.name = "SRTTR_GTAO_Denoise", .file = "Luma_SRTTR_XeGTAO.hlsl", .target = "cs_5_0", .entry = "denoise_pass_cs", .defines = NO_FINAL_APPLY},
      {.name = "SRTTR_GTAO_Apply", .file = "Luma_SRTTR_XeGTAO.hlsl", .target = "cs_5_0", .entry = "denoise_pass_cs", .defines = FINAL_APPLY},
   };
   for (const auto& shader : custom_shaders)
      Shaders::Files::AddCustom(shader);
   Effects::SMAA::SetFeatures({.morphological_edges = true, .edgeness_predication = true, .t2x = true});

   // The tonemap writes gamma 2.2 code, and compose blends the GUI over it in gamma space onto the swapchain through a UNORM view. The
   // tonemap scales the scene by game / UI paper white, so the whole canvas is at UI paper white (UI draw type 2).
   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12, .update_luma_instance_data = UpdateInstanceData}, // The game binds 0-4 and 6-10
      .textures = {.load = true}, // GT-VBAO's "fast_noise"
      .smaa = true,
      .samplers = {.upgrade = true},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::ScRgb, .borderless = true, .upgrade_buffer = true},
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 1, .gamma_correction = 1, .ui_draw_type = 2},
      .sr = {.enable = true, .hdr = true, .inverted_depth = false, .mvs_jittered = false, .auto_exposure = false},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .supported_apis = {Api::D3D11},
   });
   // The scene, TAA and tonemap outputs: fp16 removes banding in HDR highlights. The GUI layer stays RGBA8: its UNORM clamp is what
   // bounds the Bink YCbCr conversion.
   Resources::Upgrade::SetRules({.formats = {DXGI_FORMAT_R11G11B10_FLOAT}, .size_filters = Resources::Upgrade::SizeFilters::SwapchainResolution});
   for (const auto name : {"srttr_ao_a", "srttr_ao_b", "srttr_ao_history_a", "srttr_ao_history_b", "srttr_predication", "srttr_velocity", "srttr_depth", "srttr_exposure", "srttr_output", "srttr_encoded", "srttr_resolved"})
      Resources::Database::RegisterRuntimeTexture(name);

   Events events = {.on_init_device = OnInitDevice, .on_destroy_device = OnDestroyDevice, .on_init_swapchain = OnInitSwapchain, .on_present = OnPresent, .on_draw_settings = DrawSettings};
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
#endif
   D3D11::Events d3d11_events = {
      .on_shader_draw = {
         {SSAO, Ssao},
         {AMBIENT, Ambient},
         {LUMINANCE_MEASURE, MeasureLuminance},
         {TAA, Taa},
         {BLOOM_PREFILTER, BloomPrefilter},
         {TONEMAP, Tonemap},
         {FXAA, Fxaa},
         {VIDEO, Video},
      },
      .on_draw_or_dispatch = BlendedDraw,
   };
   Effects::MotionVectors::D3D11::AddEvents(events, d3d11_events, MASKS);
   SetEvents(events);
   SetEvents(d3d11_events);
#if DEVELOPMENT
   static constexpr std::pair<std::string_view, std::span<const uint32_t>> NAMES[] = {
      {"TAA", TAA},
      {"Tonemap (hdr_filter)", TONEMAP},
      {"Bloom Prefilter", BLOOM_PREFILTER},
      {"Luminance Measure", LUMINANCE_MEASURE},
      {"Compose", COMPOSE},
      {"Compose (GUI only)", COMPOSE_GUI},
      {"FXAA", FXAA},
      {"Ambient", AMBIENT},
      {"Video (Bink)", VIDEO},
      {"SSAO (MiniEngine)", SSAO},
   };
   for (const auto& [name, hashes] : NAMES)
      Shaders::Database::SetDebugName(name, hashes);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
